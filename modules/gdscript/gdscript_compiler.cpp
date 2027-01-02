/**************************************************************************/
/*  gdscript_compiler.cpp                                                 */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "gdscript_compiler.h"

#include "gdscript.h"
#include "gdscript_analyzer.h"
#include "gdscript_byte_codegen.h"
#include "gdscript_cache.h"
#include "gdscript_utility_functions.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/variant/array_storage.h"

bool GDScriptCompiler::_is_class_member_property(CodeGen &codegen, const StringName &p_name) {
	if (codegen.function_node && codegen.function_node->is_static) {
		return false;
	}

	if (_is_local_or_parameter(codegen, p_name)) {
		return false; //shadowed
	}

	return _is_class_member_property(codegen.script, p_name);
}

bool GDScriptCompiler::_is_class_member_property(GDScript *owner, const StringName &p_name) {
	GDScript *scr = owner;
	GDScriptNativeClass *nc = nullptr;
	while (scr) {
		if (scr->native.is_valid()) {
			nc = scr->native.ptr();
		}
		scr = scr->base.ptr();
	}

	ERR_FAIL_NULL_V(nc, false);

	return ClassDB::has_property(nc->get_name(), p_name);
}

bool GDScriptCompiler::_is_local_or_parameter(CodeGen &codegen, const StringName &p_name) {
	return codegen.parameters.has(p_name) || codegen.locals.has(p_name);
}

void GDScriptCompiler::_set_error(const String &p_error, const GDScriptParser::Node *p_node) {
	if (!error.is_empty()) {
		return;
	}

	error = p_error;
	if (p_node) {
		err_line = p_node->start_line;
		err_column = p_node->start_column;
	} else {
		err_line = 0;
		err_column = 0;
	}
}

GDScriptDataType GDScriptCompiler::_gdtype_from_datatype(const GDScriptParser::DataType &p_datatype, GDScript *p_owner, bool p_handle_metatype) {
	// TODO: Remove the `p_datatype.is_coroutine` condition in the future?
	if (!p_datatype.is_set() || !p_datatype.is_hard_type() || p_datatype.is_coroutine) {
		return GDScriptDataType();
	}

	GDScriptDataType result;

	switch (p_datatype.kind) {
		case GDScriptParser::DataType::VARIANT: {
			result.kind = GDScriptDataType::VARIANT;
		} break;
		case GDScriptParser::DataType::BUILTIN: {
			result.kind = GDScriptDataType::BUILTIN;
			result.builtin_type = p_datatype.builtin_type;
		} break;
		case GDScriptParser::DataType::NATIVE: {
			if (p_handle_metatype && p_datatype.is_meta_type) {
				result.kind = GDScriptDataType::NATIVE;
				result.builtin_type = Variant::OBJECT;
				// Fixes GH-82255. `GDScriptNativeClass` is obtainable in GDScript,
				// but is not a registered and exposed class, so `GDScriptNativeClass`
				// is missing from `GDScriptLanguage::get_singleton()->get_global_map()`.
				//result.native_type = GDScriptNativeClass::get_class_static();
				result.native_type = Object::get_class_static();
				break;
			}

			result.kind = GDScriptDataType::NATIVE;
			result.builtin_type = p_datatype.builtin_type;
			result.native_type = p_datatype.native_type;

#ifdef DEBUG_ENABLED
			if (unlikely(!GDScriptLanguage::get_singleton()->get_global_map().has(result.native_type))) {
				_set_error(vformat(R"(GDScript bug (please report): Native class "%s" not found.)", result.native_type), nullptr);
				return GDScriptDataType();
			}
#endif
		} break;
		case GDScriptParser::DataType::SCRIPT: {
			if (p_handle_metatype && p_datatype.is_meta_type) {
				result.kind = GDScriptDataType::NATIVE;
				result.builtin_type = Variant::OBJECT;
				result.native_type = p_datatype.script_type.is_valid() ? p_datatype.script_type->get_class_name() : Script::get_class_static();
				break;
			}

			result.kind = GDScriptDataType::SCRIPT;
			result.builtin_type = p_datatype.builtin_type;
			result.script_type_ref = p_datatype.script_type;
			result.script_type = result.script_type_ref.ptr();
			result.native_type = p_datatype.native_type;
		} break;
		case GDScriptParser::DataType::CLASS: {
			if (p_handle_metatype && p_datatype.is_meta_type) {
				result.kind = GDScriptDataType::NATIVE;
				result.builtin_type = Variant::OBJECT;
				result.native_type = GDScript::get_class_static();
				break;
			}

			result.kind = GDScriptDataType::GDSCRIPT;
			result.builtin_type = p_datatype.builtin_type;
			result.native_type = p_datatype.native_type;

			bool is_local_class = parser->has_class(p_datatype.class_type);

			Ref<GDScript> script;
			if (is_local_class) {
				script = Ref<GDScript>(main_script);
			} else {
				Error err = OK;
				script = GDScriptCache::get_shallow_script(p_datatype.script_path, err, p_owner->path);
				if (err) {
					_set_error(vformat(R"(Could not find script "%s": %s)", p_datatype.script_path, error_names[err]), nullptr);
					return GDScriptDataType();
				}
			}

			if (script.is_valid()) {
				script = Ref<GDScript>(script->find_class(p_datatype.class_type->fqcn));
			}

			if (script.is_null()) {
				_set_error(vformat(R"(Could not find class "%s" in "%s".)", p_datatype.class_type->fqcn, p_datatype.script_path), nullptr);
				return GDScriptDataType();
			} else {
				// Only hold a strong reference if the owner of the element qualified with this type is not local, to avoid cyclic references (leaks).
				// TODO: Might lead to use after free if script_type is a subclass and is used after its parent is freed.
				if (!is_local_class) {
					result.script_type_ref = script;
				}
				result.script_type = script.ptr();
				result.native_type = p_datatype.native_type;
			}
		} break;
		case GDScriptParser::DataType::ENUM:
			if (p_handle_metatype && p_datatype.is_meta_type) {
				result.kind = GDScriptDataType::BUILTIN;
				result.builtin_type = Variant::DICTIONARY;
				break;
			}

			result.kind = GDScriptDataType::BUILTIN;
			result.builtin_type = p_datatype.builtin_type;
			break;
		case GDScriptParser::DataType::RESOLVING:
		case GDScriptParser::DataType::UNRESOLVED: {
			_set_error("Parser bug (please report): converting unresolved type.", nullptr);
			return GDScriptDataType();
		}
	}

	for (int i = 0; i < p_datatype.container_element_types.size(); i++) {
		result.set_container_element_type(i, _gdtype_from_datatype(p_datatype.get_container_element_type_or_variant(i), p_owner, false));
	}

	return result;
}

static bool _is_exact_type(const PropertyInfo &p_par_type, const GDScriptDataType &p_arg_type) {
	if (!p_arg_type.has_type()) {
		return false;
	}
	if (p_par_type.type == Variant::NIL) {
		return false;
	}
	if (p_par_type.type == Variant::OBJECT) {
		if (p_arg_type.kind == GDScriptDataType::BUILTIN) {
			return false;
		}
		StringName class_name;
		if (p_arg_type.kind == GDScriptDataType::NATIVE) {
			class_name = p_arg_type.native_type;
		} else {
			class_name = p_arg_type.native_type == StringName() ? p_arg_type.script_type->get_instance_base_type() : p_arg_type.native_type;
		}
		return p_par_type.class_name == class_name || ClassDB::is_parent_class(class_name, p_par_type.class_name);
	} else {
		if (p_arg_type.kind != GDScriptDataType::BUILTIN) {
			return false;
		}
		return p_par_type.type == p_arg_type.builtin_type;
	}
}

static bool _can_use_validate_call(const MethodBind *p_method, const Vector<GDScriptCodeGenerator::Address> &p_arguments) {
	if (p_method->is_vararg()) {
		// Validated call won't work with vararg methods.
		return false;
	}
	if (p_method->get_argument_count() != p_arguments.size()) {
		// Validated call won't work with default arguments.
		return false;
	}
	MethodInfo info;
	ClassDB::get_method_info(p_method->get_instance_class(), p_method->get_name(), &info);
	for (int64_t i = 0; i < info.arguments.size(); ++i) {
		if (!_is_exact_type(info.arguments[i], p_arguments[i].type)) {
			return false;
		}
	}
	return true;
}

// Lower a complete straight-line region or leave it to normal code generation.
// Register zero is reserved for the iteration index in counted loops.
struct GDScriptCompiler::UnboxedArithmeticBuilder {
	using Address = GDScriptCodeGenerator::Address;
	using Loop = GDScriptFunction::UnboxedLoop;
	using Identifier = GDScriptParser::IdentifierNode;
	using Expression = GDScriptParser::ExpressionNode;
	using Assignment = GDScriptParser::AssignmentNode;

	struct Slot {
		Address address;
		Variant constant;
		Variant::Type type = Variant::NIL;
		bool write_back = false;
	};

	CodeGen &codegen;
	const StringName iterator;
	HashMap<StringName, int> leaf_values;
	LocalVector<Slot> slots;
	LocalVector<int> body;

	UnboxedArithmeticBuilder(CodeGen &p_codegen, const StringName &p_iterator) :
			codegen(p_codegen), iterator(p_iterator) {
		slots.resize(1);
		slots[0].type = Variant::INT;
	}

	int allocate(Variant::Type p_type) {
		if (slots.size() >= Loop::MAX_SLOTS || (p_type != Variant::INT && p_type != Variant::FLOAT && p_type != Variant::VECTOR3)) {
			return -1;
		}
		int reg = slots.size();
		slots.resize(reg + 1);
		slots[reg].type = p_type;
		return reg;
	}

	int bind(const Expression *p_expr, bool p_write) {
		if (p_expr->is_constant && !p_write) {
			int reg = allocate(p_expr->reduced_value.get_type());
			if (reg >= 0) {
				slots[reg].constant = p_expr->reduced_value;
			}
			return reg;
		}
		if (p_expr->type != GDScriptParser::Node::IDENTIFIER) {
			return -1;
		}
		const Identifier *id = static_cast<const Identifier *>(p_expr);
		if (iterator == StringName()) {
			// Leaf definitions are versioned. A new assignment never overwrites
			// an earlier value, including one shared by a local copy.
			if (id->source != Identifier::LOCAL_VARIABLE && id->source != Identifier::FUNCTION_PARAMETER) {
				return -1;
			}
			const int *slot = leaf_values.getptr(id->name);
			return slot ? *slot : -1;
		}
		if (id->name == iterator) {
			return !p_write && id->source == Identifier::LOCAL_ITERATOR ? 0 : -1;
		}

		const Address *address = nullptr;
		if (id->source == Identifier::LOCAL_VARIABLE) {
			address = codegen.locals.getptr(id->name);
		} else if (id->source == Identifier::FUNCTION_PARAMETER) {
			address = codegen.parameters.getptr(id->name);
		}
		if (!address || address->type.kind != GDScriptDataType::BUILTIN ||
				(address->mode != Address::LOCAL_VARIABLE && address->mode != Address::FUNCTION_PARAMETER)) {
			return -1;
		}
		for (uint32_t i = 1; i < slots.size(); i++) {
			if (slots[i].address.mode == address->mode && slots[i].address.address == address->address) {
				slots[i].write_back |= p_write;
				return i;
			}
		}
		int reg = allocate(address->type.builtin_type);
		if (reg >= 0) {
			slots[reg].address = *address;
			slots[reg].write_back = p_write;
		}
		return reg;
	}

	int emit(Variant::Operator p_op, int p_a, int p_b, int p_target) {
		if (p_a < 0 || p_b < 0 || body.size() >= Loop::MAX_OPS * Loop::OP_WORDS) {
			return -1;
		}
		const Variant::Type type = slots[p_a].type;
		const Variant::Type right = slots[p_b].type;
		Loop::Op op;
		if (type == Variant::INT && right == Variant::INT && p_op == Variant::OP_ADD) {
			op = Loop::IADD;
		} else if (type == Variant::INT && right == Variant::INT && p_op == Variant::OP_SUBTRACT) {
			op = Loop::ISUB;
		} else if (type == Variant::INT && right == Variant::INT && p_op == Variant::OP_MULTIPLY) {
			op = Loop::IMUL;
		} else if (type == Variant::FLOAT && right == Variant::FLOAT && p_op == Variant::OP_ADD) {
			op = Loop::FADD;
		} else if (type == Variant::FLOAT && right == Variant::FLOAT && p_op == Variant::OP_SUBTRACT) {
			op = Loop::FSUB;
		} else if (type == Variant::FLOAT && right == Variant::FLOAT && p_op == Variant::OP_MULTIPLY) {
			op = Loop::FMUL;
		} else if (type == Variant::VECTOR3 && right == Variant::VECTOR3 && p_op == Variant::OP_ADD) {
			op = Loop::VADD;
		} else if (type == Variant::VECTOR3 && right == Variant::VECTOR3 && p_op == Variant::OP_SUBTRACT) {
			op = Loop::VSUB;
		} else if (type == Variant::VECTOR3 && right == Variant::FLOAT && p_op == Variant::OP_MULTIPLY) {
			op = Loop::VSCALE;
		} else {
			return -1;
		}
		int dst = p_target < 0 ? allocate(type) : p_target;
		if (dst < 0 || slots[dst].type != type) {
			return -1;
		}
		body.push_back(op);
		body.push_back(dst);
		body.push_back(p_a);
		body.push_back(p_b);
		return dst;
	}

	int expression(const Expression *p_expr, int p_target = -1, int p_depth = 0) {
		if (p_depth >= Loop::MAX_OPS) {
			return -1;
		}
		if (p_expr->type != GDScriptParser::Node::BINARY_OPERATOR || p_expr->is_constant) {
			// Bare assignment and copies need the full assignment semantics.
			return p_target == -1 ? bind(p_expr, false) : -1;
		}
		const auto *binary = static_cast<const GDScriptParser::BinaryOpNode *>(p_expr);
		int left = expression(binary->left_operand, -1, p_depth + 1);
		if (left < 0) {
			return -1;
		}
		int right = expression(binary->right_operand, -1, p_depth + 1);
		return emit(binary->variant_op, left, right, p_target);
	}

	bool build(const GDScriptParser::SuiteNode *p_block) {
		if (p_block->statements.is_empty() || p_block->statements.size() > Loop::MAX_OPS) {
			return false;
		}
		for (const auto *statement : p_block->statements) {
			if (statement->type != GDScriptParser::Node::ASSIGNMENT) {
				return false;
			}
			const auto *assignment = static_cast<const Assignment *>(statement);
			int dst = bind(assignment->assignee, true);
			if (dst < 0 || assignment->use_conversion_assign) {
				return false;
			}
			if (assignment->operation == Assignment::OP_NONE) {
				if (expression(assignment->assigned_value, dst) < 0) {
					return false;
				}
			} else if (emit(assignment->variant_op, dst, expression(assignment->assigned_value), dst) < 0) {
				return false;
			}
		}
		return true;
	}

	// Recognize complete register programs, not source spellings. A dead
	// final operation or a different operand order must not change the result.
	GDScriptFunction::InlineLeaf inline_shape(int p_argc, int p_result) const {
		using Shape = GDScriptFunction::InlineLeaf;
		if (p_argc == 2 && body.size() == Loop::OP_WORDS && p_result == 3 &&
				body[1] == 3 && body[2] == 1 && body[3] == 2) {
			switch (body[0]) {
				case Loop::IADD:
				case Loop::FADD:
				case Loop::VADD:
					return Shape::ADD;
				case Loop::ISUB:
				case Loop::FSUB:
				case Loop::VSUB:
					return Shape::SUBTRACT;
				case Loop::IMUL:
				case Loop::FMUL:
				case Loop::VSCALE:
					return Shape::MULTIPLY;
			}
		}
		if (p_argc == 3 && body.size() == 2 * Loop::OP_WORDS && p_result == 5 &&
				body[1] == 4 && body[2] == 2 && body[3] == 3 &&
				body[5] == 5 && body[6] == 1 && body[7] == 4 &&
				(body[0] == Loop::IMUL || body[0] == Loop::FMUL || body[0] == Loop::VSCALE)) {
			if (body[4] == Loop::IADD || body[4] == Loop::FADD || body[4] == Loop::VADD) {
				return Shape::ADD_PRODUCT;
			}
			if (body[4] == Loop::ISUB || body[4] == Loop::FSUB || body[4] == Loop::VSUB) {
				return Shape::SUBTRACT_PRODUCT;
			}
		}
		return Shape::NONE;
	}

	// Leaf format: result register, constant count, one exact type per
	// parameter, [register, pool index] for constants, then arithmetic ops.
	// A negative result register marks a two-exit leaf. Its body starts
	// with [comparison, lhs, rhs, true word count, true reg, false reg].
	Vector<int> finish_leaf(uint32_t p_argc, int p_result) {
		Vector<int> program;
		program.push_back(p_result);
		program.push_back(0);
		for (uint32_t i = 1; i <= p_argc; i++) {
			program.push_back(slots[i].type);
		}
		int constants = 0;
		for (uint32_t i = 1; i < slots.size(); i++) {
			if (slots[i].constant.get_type() != Variant::NIL) {
				program.push_back(i);
				program.push_back(codegen.add_constant(slots[i].constant).address);
				constants++;
			}
		}
		program.write[1] = constants;
		for (int word : body) {
			program.push_back(word);
		}
		return program;
	}

	Vector<int> build_branch_leaf(const GDScriptParser::FunctionNode *p_func) {
		using Node = GDScriptParser::Node;
		const auto &statements = p_func->body->statements;
		const auto *branch = static_cast<const GDScriptParser::IfNode *>(statements[0]);
		// Accept exactly "if ...: return ...; return ..." or a terminal
		// if/else. Never cross a join or discard an intervening statement.
		if (!branch->condition || branch->condition->type != Node::BINARY_OPERATOR ||
				!branch->true_block || branch->true_block->statements.size() != 1 ||
				(branch->false_block ? (statements.size() != 1 || branch->false_block->statements.size() != 1) : statements.size() != 2)) {
			return {};
		}
		const auto *condition = static_cast<const GDScriptParser::BinaryOpNode *>(branch->condition);
		switch (condition->variant_op) {
			case Variant::OP_EQUAL:
			case Variant::OP_NOT_EQUAL:
			case Variant::OP_LESS:
			case Variant::OP_LESS_EQUAL:
			case Variant::OP_GREATER:
			case Variant::OP_GREATER_EQUAL:
				break;
			default:
				return {};
		}
		// The comparison itself reads only parameters and constants. Each arm
		// then has its own straight-line program, with no speculative work.
		int lhs = bind(condition->left_operand, false);
		int rhs = bind(condition->right_operand, false);
		if (lhs < 0 || rhs < 0) {
			return {};
		}
		auto lower_return = [&](const Node *p_node) {
			if (p_node->type != Node::RETURN) {
				return -1;
			}
			const auto *ret = static_cast<const GDScriptParser::ReturnNode *>(p_node);
			return ret->return_value && !ret->void_return && !ret->use_conversion ? expression(ret->return_value) : -1;
		};
		body.resize(6);
		body[0] = condition->variant_op;
		body[1] = lhs;
		body[2] = rhs;
		const int yes = lower_return(branch->true_block->statements[0]);
		body[3] = body.size() - 6;
		const int no = lower_return(branch->false_block ? branch->false_block->statements[0] : statements[1]);
		if (yes < 0 || no < 0) {
			return {};
		}
		for (const Slot &slot : slots) {
			if (slot.type != Variant::INT) {
				return {};
			}
		}
		body[4] = yes;
		body[5] = no;
		return finish_leaf(p_func->parameters.size(), -1);
	}

	Vector<int> build_leaf(GDScriptCompiler &p_compiler, const GDScriptParser::FunctionNode *p_func, const GDScriptDataType &p_return) {
		if (p_return.kind != GDScriptDataType::BUILTIN || (p_return.builtin_type != Variant::INT && p_return.builtin_type != Variant::FLOAT && p_return.builtin_type != Variant::VECTOR3)) {
			return {};
		}
		const auto &statements = p_func->body->statements;
		// Include unused parameters: a bad argument still has to raise an error.
		for (const auto *param : p_func->parameters) {
			const Address *addr = codegen.parameters.getptr(param->identifier->name);
			if (!addr || addr->type.kind != GDScriptDataType::BUILTIN) {
				return {};
			}
			int slot = allocate(addr->type.builtin_type);
			if (slot < 0) {
				return {};
			}
			leaf_values.insert(param->identifier->name, slot);
		}
		if (!statements.is_empty() && statements[0]->type == GDScriptParser::Node::IF && p_return.builtin_type == Variant::INT) {
			return build_branch_leaf(p_func);
		}
		if (statements.is_empty() || statements[statements.size() - 1]->type != GDScriptParser::Node::RETURN) {
			return {};
		}
		const auto *ret = static_cast<const GDScriptParser::ReturnNode *>(statements[statements.size() - 1]);
		if (!ret->return_value || ret->void_return || ret->use_conversion) {
			return {};
		}
		for (uint32_t i = 0; i + 1 < statements.size(); i++) {
			const auto *statement = statements[i];
			if (statement->type == GDScriptParser::Node::VARIABLE) {
				const auto *local = static_cast<const GDScriptParser::VariableNode *>(statement);
				if (!local->initializer || local->use_conversion_assign) {
					return {};
				}
				const GDScriptDataType type = p_compiler._gdtype_from_datatype(local->type_constraint, codegen.script);
				const int value = expression(local->initializer);
				if (value < 0 || type.kind != GDScriptDataType::BUILTIN || slots[value].type != type.builtin_type) {
					return {};
				}
				leaf_values.insert(local->identifier->name, value);
			} else if (statement->type == GDScriptParser::Node::ASSIGNMENT) {
				const auto *assignment = static_cast<const Assignment *>(statement);
				if (assignment->assignee->type != GDScriptParser::Node::IDENTIFIER || assignment->use_conversion_assign) {
					return {};
				}
				const int old = bind(assignment->assignee, true);
				if (old < 0) {
					return {};
				}
				int value = expression(assignment->assigned_value);
				if (assignment->operation != Assignment::OP_NONE) {
					value = emit(assignment->variant_op, old, value, -1);
				}
				if (value < 0 || slots[value].type != slots[old].type) {
					return {};
				}
				const auto *id = static_cast<const Identifier *>(assignment->assignee);
				leaf_values.insert(id->name, value);
			} else {
				return {};
			}
		}
		const int result = expression(ret->return_value);
		if (result < 0 || body.is_empty() || slots[result].type != p_return.builtin_type) {
			return {};
		}
		return finish_leaf(p_func->parameters.size(), result);
	}

	void write(const Address &p_count) {
		LocalVector<GDScriptCodeGenerator::LoopBinding> bindings;
		for (uint32_t i = 1; i < slots.size(); i++) {
			const Slot &slot = slots[i];
			if (slot.constant.get_type() != Variant::NIL) {
				bindings.push_back({ codegen.add_constant(slot.constant), int(i), false });
			} else if (slot.address.mode != Address::NIL) {
				bindings.push_back({ slot.address, int(i), slot.write_back });
			}
		}
		codegen.generator->write_unboxed_loop(p_count, bindings, body);
	}
};

// Recognize a whole side-effect-free loop. The regular loop is still emitted:
// the runtime checks representation, writability and both lengths before entry.
int GDScriptCompiler::_try_array_loop(CodeGen &codegen, const GDScriptParser::ForNode *p_for, bool p_range) {
#if defined(DEBUG_ENABLED) || defined(TOOLS_ENABLED)
	return -1;
#else
	using Node = GDScriptParser::Node;
	using Expr = GDScriptParser::ExpressionNode;
	using Id = GDScriptParser::IdentifierNode;
	using Binary = GDScriptParser::BinaryOpNode;
	using Assignment = GDScriptParser::AssignmentNode;
	using Address = GDScriptCodeGenerator::Address;
	using Loop = ArrayStorage::Loop;
	GDScriptLanguage *language = GDScriptLanguage::get_singleton();
	if (language->should_track_call_stack() || language->should_track_locals() || p_for->use_conversion_assign ||
			p_for->loop->statements.is_empty() || p_for->loop->statements.size() > ArrayStorage::MAX_STEPS) {
		return -1;
	}
	const Expr *bound = p_range ? static_cast<const GDScriptParser::CallNode *>(p_for->list)->arguments[0] : p_for->list;
	const GDScriptDataType count_type = _gdtype_from_datatype(bound->type_constraint, codegen.script);
	if (count_type.kind != GDScriptDataType::BUILTIN || count_type.builtin_type != Variant::INT) {
		return -1;
	}

	auto resolve = [&](const Expr *p_expr) -> Address {
		if (p_expr->type != Node::IDENTIFIER || p_expr->is_constant) {
			return Address();
		}
		const auto *id = static_cast<const Id *>(p_expr);
		const Address *local = nullptr;
		if (id->source == Id::LOCAL_VARIABLE) {
			local = codegen.locals.getptr(id->name);
		} else if (id->source == Id::FUNCTION_PARAMETER) {
			local = codegen.parameters.getptr(id->name);
		} else if (id->source == Id::MEMBER_VARIABLE && (!codegen.function_node || !codegen.function_node->is_static)) {
			const GDScript::MemberInfo *info = codegen.script->member_indices.getptr(id->name);
			if (info && info->getter == StringName() && info->setter == StringName()) {
				return Address(Address::MEMBER, info->index, info->data_type);
			}
		}
		return local ? *local : Address();
	};
	// Evaluating a chained bound can create a temporary RefCounted whose
	// destruction runs user code when the loop body reuses a slot. A slot
	// need not appear in the pending-clear list to be reused (notably in
	// 4.7). Only optimize simple counts and size() on a plain array.
	if (!bound->is_constant && resolve(bound).mode == Address::NIL) {
		if (bound->type != Node::CALL) {
			return -1;
		}
		const auto *call = static_cast<const GDScriptParser::CallNode *>(bound);
		if (call->is_super || call->get_callee_type() != Node::SUBSCRIPT || call->function_name != SNAME("size") || !call->arguments.is_empty()) {
			return -1;
		}
		const auto *sub = static_cast<const GDScriptParser::SubscriptNode *>(call->callee);
		const Address container = resolve(sub->base);
		if (!sub->is_attribute || container.type.kind != GDScriptDataType::BUILTIN ||
				(container.type.builtin_type != Variant::ARRAY && container.type.builtin_type < Variant::PACKED_BYTE_ARRAY)) {
			return -1;
		}
	}
	auto indexed = [&](const Expr *p_expr) -> Address {
		if (p_expr->type != Node::SUBSCRIPT) {
			return Address();
		}
		const auto *sub = static_cast<const GDScriptParser::SubscriptNode *>(p_expr);
		if (sub->is_attribute || sub->index->type != Node::IDENTIFIER) {
			return Address();
		}
		const auto *id = static_cast<const Id *>(sub->index);
		return id->source == Id::LOCAL_ITERATOR && id->name == p_for->variable->name ? resolve(sub->base) : Address();
	};
	auto element = [](const Address &p_addr) -> Variant::Type {
		if (p_addr.type.kind != GDScriptDataType::BUILTIN) {
			return Variant::NIL;
		}
		switch (p_addr.type.builtin_type) {
			case Variant::ARRAY: {
				if (p_addr.type.has_container_element_type(0)) {
					const GDScriptDataType type = p_addr.type.get_container_element_type(0);
					if (type.kind == GDScriptDataType::BUILTIN &&
							(type.builtin_type == Variant::INT || type.builtin_type == Variant::FLOAT ||
									type.builtin_type == Variant::VECTOR2 || type.builtin_type == Variant::VECTOR3)) {
						return type.builtin_type;
					}
				}
				return Variant::NIL;
			}
			case Variant::PACKED_INT64_ARRAY:
				return Variant::INT;
			case Variant::PACKED_FLOAT64_ARRAY:
				return Variant::FLOAT;
			case Variant::PACKED_VECTOR2_ARRAY:
				return Variant::VECTOR2;
			case Variant::PACKED_VECTOR3_ARRAY:
				return Variant::VECTOR3;
			default:
				return Variant::NIL;
		}
	};

	auto same = [](const Address &a, const Address &b) {
		return a.mode == b.mode && a.address == b.address;
	};
	auto factor = [&](const Expr *p_expr) -> Address {
		if (p_expr->is_constant && p_expr->reduced_value.get_type() == Variant::FLOAT) {
			return codegen.add_constant(p_expr->reduced_value);
		}
		return resolve(p_expr);
	};
#ifndef _3D_DISABLED
	// Both forms call the native setter on the exact, unscripted Node3D
	// targets accepted by the VM. On a miss the original method call or
	// property assignment must execute with its own dispatch semantics.
	Address publish_targets;
	Address publish_source;
	{
		const Node *statement = p_for->loop->statements[p_for->loop->statements.size() - 1];
		const Expr *receiver = nullptr;
		const Expr *value = nullptr;
		if (statement->type == Node::CALL) {
			const auto *call = static_cast<const GDScriptParser::CallNode *>(statement);
			if (!call->is_super && !call->is_static && call->get_callee_type() == Node::SUBSCRIPT &&
					call->function_name == SNAME("set_position") && call->arguments.size() == 1) {
				const auto *method = static_cast<const GDScriptParser::SubscriptNode *>(call->callee);
				if (method->is_attribute && method->attribute->name == call->function_name) {
					receiver = method->base;
					value = call->arguments[0];
				}
			}
		} else if (statement->type == Node::ASSIGNMENT) {
			const auto *assign = static_cast<const Assignment *>(statement);
			if (!assign->use_conversion_assign && assign->operation == Assignment::OP_NONE && assign->assignee->type == Node::SUBSCRIPT) {
				const auto *property = static_cast<const GDScriptParser::SubscriptNode *>(assign->assignee);
				if (property->is_attribute && property->attribute->name == SNAME("position")) {
					receiver = property->base;
					value = assign->assigned_value;
				}
			}
		}
		if (receiver) {
			const Address targets = indexed(receiver);
			const Address source = indexed(value);
			if (targets.type.kind != GDScriptDataType::BUILTIN || targets.type.builtin_type != Variant::ARRAY ||
					!targets.type.has_container_element_type(0) || element(source) != Variant::VECTOR3) {
				return -1;
			}
			const GDScriptDataType type = targets.type.get_container_element_type(0);
			if (type.kind != GDScriptDataType::NATIVE || type.native_type != SNAME("Node3D")) {
				return -1;
			}
			if (p_for->loop->statements.size() == 1) {
				return codegen.generator->write_position_loop(p_range, targets, source);
			}
			publish_targets = targets;
			publish_source = source;
		}
	}
#endif
	LocalVector<GDScriptCodeGenerator::ArrayStep> steps;
	for (const auto *statement : p_for->loop->statements) {
#ifndef _3D_DISABLED
		if (publish_targets.mode != Address::NIL && steps.size() + 1 == p_for->loop->statements.size()) {
			// Only publish the array we just updated. A callback-free setter
			// cannot observe arithmetic on other indices.
			if (steps.is_empty() || !same(steps[steps.size() - 1].dst, publish_source)) {
				return -1;
			}
			steps.push_back({ publish_targets, publish_source, Address(), GDScriptFunction::ARRAY_PUBLISH_POSITION, int(Variant::VECTOR3), -1 });
			break;
		}
#endif
		if (statement->type != Node::ASSIGNMENT) {
			return -1;
		}
		const auto *assign = static_cast<const Assignment *>(statement);
		if (assign->use_conversion_assign) {
			return -1;
		}
		const Expr *rhs = assign->assigned_value;
		Address dst = indexed(assign->assignee);
		Address src;
		Address scale;
		Loop op;
		int method = -1;
		if (rhs->type == Node::CALL) {
			// Only bare self calls with an exact, side-effect-free argument
			// list are candidates. The live leaf is checked by the VM.
			const auto *call = static_cast<const GDScriptParser::CallNode *>(rhs);
			const StringName &name = call->function_name;
			if (assign->operation != Assignment::OP_NONE || call->is_super || call->is_static ||
					codegen.is_static || (codegen.function_node && codegen.function_node->is_static) ||
					call->get_callee_type() != Node::IDENTIFIER || (call->arguments.size() != 2 && call->arguments.size() != 3) ||
					name == SNAME("new") || name == SNAME("_ready") || name == SNAME("free") ||
					GDScriptParser::get_builtin_type(name) < Variant::VARIANT_MAX || Variant::has_utility_function(name) ||
					GDScriptUtilityFunctions::function_exists(name) || ClassDB::has_method(codegen.script->native->get_name(), name)) {
				return -1;
			}
			if (dst.mode == Address::NIL) {
				// One accumulator, with loop-invariant operands in distinct stack
				// slots. The count was already copied by the normal for setup.
				auto local = [](const Address &p_addr, Variant::Type p_type) {
					return (p_addr.mode == Address::LOCAL_VARIABLE || p_addr.mode == Address::FUNCTION_PARAMETER) &&
							p_addr.type.kind == GDScriptDataType::BUILTIN && p_addr.type.builtin_type == p_type;
				};
				dst = resolve(assign->assignee);
				src = resolve(call->arguments[1]);
				const Variant::Type type = dst.type.builtin_type;
				if (p_for->loop->statements.size() != 1 || (type != Variant::INT && type != Variant::FLOAT && type != Variant::VECTOR3) ||
						!local(dst, type) || !local(src, type) || same(dst, src) || !same(dst, resolve(call->arguments[0]))) {
					return -1;
				}
				if (call->arguments.size() == 3) {
					scale = resolve(call->arguments[2]);
					if (!local(scale, type == Variant::INT ? Variant::INT : Variant::FLOAT) || same(dst, scale)) {
						return -1;
					}
				}
				return codegen.generator->write_leaf_recurrence(p_range, dst, src, scale, codegen.generator->add_or_get_name(name));
			}
			if (!same(dst, indexed(call->arguments[0]))) {
				return -1;
			}
			src = indexed(call->arguments[1]);
			if (element(dst) != element(src) || dst.type.builtin_type != src.type.builtin_type) {
				return -1;
			}
			if (call->arguments.size() == 3) {
				scale = factor(call->arguments[2]);
				if (element(dst) == Variant::INT || scale.type.kind != GDScriptDataType::BUILTIN || scale.type.builtin_type != Variant::FLOAT) {
					return -1;
				}
				op = Loop::ADD_SCALED;
			} else {
				op = Loop::ADD;
			}
			method = codegen.generator->add_or_get_name(name);
		} else if (dst.mode == Address::NIL) {
			dst = resolve(assign->assignee);
			src = indexed(rhs);
			if (assign->operation != Assignment::OP_ADDITION || (dst.mode != Address::LOCAL_VARIABLE && dst.mode != Address::FUNCTION_PARAMETER) ||
					dst.type.kind != GDScriptDataType::BUILTIN || dst.type.builtin_type != element(src)) {
				return -1;
			}
			op = Loop::SUM;
		} else {
			if (assign->operation == Assignment::OP_NONE) {
				op = Loop::COPY;
				if (rhs->type == Node::BINARY_OPERATOR) {
					const auto *binary = static_cast<const Binary *>(rhs);
					if (binary->operation == Binary::OP_ADDITION || binary->operation == Binary::OP_SUBTRACTION) {
						if (!same(indexed(binary->left_operand), dst)) {
							return -1;
						}
						op = binary->operation == Binary::OP_ADDITION ? Loop::ADD : Loop::SUBTRACT;
						rhs = binary->right_operand;
					}
				}
			} else if (assign->operation == Assignment::OP_ADDITION || assign->operation == Assignment::OP_SUBTRACTION) {
				op = assign->operation == Assignment::OP_ADDITION ? Loop::ADD : Loop::SUBTRACT;
			} else if (assign->operation == Assignment::OP_MULTIPLICATION) {
				op = Loop::SCALE;
				scale = factor(rhs);
				src = dst;
			} else {
				return -1;
			}
			if (op != Loop::SCALE) {
				if (rhs->type == Node::BINARY_OPERATOR) {
					const auto *mul = static_cast<const Binary *>(rhs);
					if (mul->operation != Binary::OP_MULTIPLICATION) {
						return -1;
					}
					scale = factor(mul->right_operand);
					rhs = mul->left_operand;
					op = op == Loop::COPY ? Loop::SCALE : (op == Loop::ADD ? Loop::ADD_SCALED : Loop::SUBTRACT_SCALED);
				}
				src = indexed(rhs);
			}
			if (element(dst) != element(src) || dst.type.builtin_type != src.type.builtin_type) {
				return -1;
			}
			if ((op == Loop::SCALE || op == Loop::ADD_SCALED || op == Loop::SUBTRACT_SCALED) &&
					(element(dst) == Variant::INT || scale.type.kind != GDScriptDataType::BUILTIN || scale.type.builtin_type != Variant::FLOAT)) {
				return -1;
			}
		}
		if (element(src) == Variant::NIL) {
			return -1;
		}

		// Reordering indices is unsafe if a reduction changes a factor
		// or if two reductions carry state through the same scalar.
		for (const auto &prior : steps) {
			if ((op == Loop::SUM && (same(prior.dst, dst) || same(prior.scale, dst))) ||
					(prior.op == int(Loop::SUM) && same(prior.dst, scale))) {
				return -1;
			}
		}
#ifndef _3D_DISABLED
		if (publish_targets.mode != Address::NIL && (op == Loop::SUM || element(src) != Variant::VECTOR3)) {
			return -1;
		}
#endif
		steps.push_back({ dst, src, scale, int(op), int(element(src)), method });
	}
	return codegen.generator->write_array_loop(p_range, steps);
#endif
}

bool GDScriptCompiler::_try_unboxed_loop(CodeGen &codegen, Error &r_error, const GDScriptParser::ForNode *p_for) {
#ifdef DEBUG_ENABLED
	return false;
#else
	GDScriptLanguage *language = GDScriptLanguage::get_singleton();
	if (language->should_track_call_stack() || language->should_track_locals() || p_for->use_conversion_assign) {
		return false;
	}
	const GDScriptDataType count_type = _gdtype_from_datatype(p_for->list->type_constraint, codegen.script);
	if (count_type.kind != GDScriptDataType::BUILTIN || count_type.builtin_type != Variant::INT) {
		return false;
	}
	UnboxedArithmeticBuilder plan(codegen, p_for->variable->name);
	if (!plan.build(p_for->loop)) {
		return false;
	}

	// Do not emit any code until the full body is known to be safe.
	const GDScriptCodeGenerator::Address count = _parse_expression(codegen, r_error, p_for->list);
	if (r_error == OK) {
		plan.write(count);
		if (count.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
			codegen.generator->pop_temporary();
		}
	}
	return true;
#endif
}

bool GDScriptCompiler::_try_add_scaled_vector3(CodeGen &codegen, const GDScriptCodeGenerator::Address &p_target, const GDScriptParser::AssignmentNode *p_assignment) {
#ifdef DEBUG_ENABLED
	return false;
#else
	if (p_assignment->operation != GDScriptParser::AssignmentNode::OP_ADDITION || p_assignment->use_conversion_assign ||
			p_target.mode != GDScriptCodeGenerator::Address::LOCAL_VARIABLE || p_target.type.kind != GDScriptDataType::BUILTIN ||
			p_target.type.builtin_type != Variant::VECTOR3 || p_assignment->assigned_value->type != GDScriptParser::Node::BINARY_OPERATOR ||
			p_assignment->assigned_value->is_constant) {
		return false;
	}
	const auto *binary = static_cast<const GDScriptParser::BinaryOpNode *>(p_assignment->assigned_value);
	if (binary->operation != GDScriptParser::BinaryOpNode::OP_MULTIPLICATION) {
		return false;
	}

	// Only fold side-effect-free operands. Calls, member reads and dynamic
	// types must retain normal evaluation, including their order and errors.
	auto local_address = [&codegen](const GDScriptParser::ExpressionNode *p_operand) -> const GDScriptCodeGenerator::Address * {
		if (p_operand->type != GDScriptParser::Node::IDENTIFIER || p_operand->is_constant) {
			return nullptr;
		}
		const auto *id = static_cast<const GDScriptParser::IdentifierNode *>(p_operand);
		if (id->source == GDScriptParser::IdentifierNode::FUNCTION_PARAMETER) {
			return codegen.parameters.getptr(id->name);
		}
		return id->source == GDScriptParser::IdentifierNode::LOCAL_VARIABLE ? codegen.locals.getptr(id->name) : nullptr;
	};

	const auto *vector = local_address(binary->left_operand);
	if (!vector || vector->type.kind != GDScriptDataType::BUILTIN || vector->type.builtin_type != Variant::VECTOR3) {
		return false;
	}
	if (binary->right_operand->is_constant && binary->right_operand->reduced_value.get_type() == Variant::FLOAT) {
		codegen.generator->write_add_scaled_vector3(p_target, *vector, codegen.add_constant(binary->right_operand->reduced_value));
		return true;
	}

	const auto *scale = local_address(binary->right_operand);
	if (!scale || scale->type.kind != GDScriptDataType::BUILTIN || scale->type.builtin_type != Variant::FLOAT) {
		return false;
	}
	codegen.generator->write_add_scaled_vector3(p_target, *vector, *scale);
	return true;
#endif
}

GDScriptCodeGenerator::Address GDScriptCompiler::_parse_expression(CodeGen &codegen, Error &r_error, const GDScriptParser::ExpressionNode *p_expression, bool p_root, bool p_initializer) {
	if (p_expression->is_constant && !(p_expression->type_constraint.is_meta_type && p_expression->type_constraint.kind == GDScriptParser::DataType::CLASS)) {
		return codegen.add_constant(p_expression->reduced_value);
	}

	GDScriptCodeGenerator *gen = codegen.generator;

	switch (p_expression->type) {
		case GDScriptParser::Node::IDENTIFIER: {
			// Look for identifiers in current scope.
			const GDScriptParser::IdentifierNode *in = static_cast<const GDScriptParser::IdentifierNode *>(p_expression);

			StringName identifier = in->name;

			switch (in->source) {
				// LOCALS.
				case GDScriptParser::IdentifierNode::FUNCTION_PARAMETER:
				case GDScriptParser::IdentifierNode::LOCAL_VARIABLE:
				case GDScriptParser::IdentifierNode::LOCAL_CONSTANT:
				case GDScriptParser::IdentifierNode::LOCAL_ITERATOR:
				case GDScriptParser::IdentifierNode::LOCAL_BIND: {
					// Try function parameters.
					if (codegen.parameters.has(identifier)) {
						return codegen.parameters[identifier];
					}

					// Try local variables and constants.
					if (!p_initializer && codegen.locals.has(identifier)) {
						return codegen.locals[identifier];
					}
				} break;

				// MEMBERS.
				case GDScriptParser::IdentifierNode::MEMBER_VARIABLE:
				case GDScriptParser::IdentifierNode::MEMBER_FUNCTION:
				case GDScriptParser::IdentifierNode::MEMBER_SIGNAL:
				case GDScriptParser::IdentifierNode::INHERITED_VARIABLE: {
					// Try class members.
					if (_is_class_member_property(codegen, identifier)) {
						// Get property.
						GDScriptCodeGenerator::Address temp = codegen.add_temporary(_gdtype_from_datatype(p_expression->type_constraint, codegen.script));
						gen->write_get_member(temp, identifier);
						return temp;
					}

					// Try members.
					if (!codegen.function_node || !codegen.function_node->is_static) {
						// Try member variables.
						if (codegen.script->member_indices.has(identifier)) {
							if (codegen.script->member_indices[identifier].getter != StringName() && codegen.script->member_indices[identifier].getter != codegen.function_name) {
								// Perform getter.
								GDScriptCodeGenerator::Address temp = codegen.add_temporary(codegen.script->member_indices[identifier].data_type);
								Vector<GDScriptCodeGenerator::Address> args; // No argument needed.
								gen->write_call_self(temp, codegen.script->member_indices[identifier].getter, args);
								return temp;
							} else {
								// No getter or inside getter: direct member access.
								int idx = codegen.script->member_indices[identifier].index;
								return GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::MEMBER, idx, codegen.script->get_member_type(identifier));
							}
						}
					}

					// Try methods and signals (can be Callable and Signal).
					{
						// Search upwards through parent classes:
						const GDScriptParser::ClassNode *base_class = codegen.class_node;
						while (base_class != nullptr) {
							if (base_class->has_member(identifier)) {
								const GDScriptParser::ClassNode::Member &member = base_class->get_member(identifier);
								if (member.type == GDScriptParser::ClassNode::Member::FUNCTION || member.type == GDScriptParser::ClassNode::Member::SIGNAL) {
									// Get like it was a property.
									GDScriptCodeGenerator::Address temp = codegen.add_temporary(); // TODO: Get type here.

									GDScriptCodeGenerator::Address base(GDScriptCodeGenerator::Address::SELF);
									if (member.type == GDScriptParser::ClassNode::Member::FUNCTION && member.function->is_static) {
										base = GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::CLASS);
									}

									gen->write_get_named(temp, identifier, base);
									return temp;
								}
							}
							base_class = base_class->base_type.class_type;
						}

						// Try in native base.
						GDScript *scr = codegen.script;
						GDScriptNativeClass *nc = nullptr;
						while (scr) {
							if (scr->native.is_valid()) {
								nc = scr->native.ptr();
							}
							scr = scr->base.ptr();
						}

						if (nc && (identifier == CoreStringName(free_) || ClassDB::has_signal(nc->get_name(), identifier) || ClassDB::has_method(nc->get_name(), identifier))) {
							// Get like it was a property.
							GDScriptCodeGenerator::Address temp = codegen.add_temporary(); // TODO: Get type here.
							GDScriptCodeGenerator::Address self(GDScriptCodeGenerator::Address::SELF);

							gen->write_get_named(temp, identifier, self);
							return temp;
						}
					}
				} break;
				case GDScriptParser::IdentifierNode::MEMBER_CONSTANT:
				case GDScriptParser::IdentifierNode::MEMBER_CLASS: {
					// Try class constants.
					GDScript *owner = codegen.script;
					while (owner) {
						GDScript *scr = owner;
						GDScriptNativeClass *nc = nullptr;

						while (scr) {
							if (scr->constants.has(identifier)) {
								return codegen.add_constant(scr->constants[identifier]); // TODO: Get type here.
							}
							if (scr->native.is_valid()) {
								nc = scr->native.ptr();
							}
							scr = scr->base.ptr();
						}

						// Class C++ integer constant.
						if (nc) {
							bool success = false;
							int64_t constant = ClassDB::get_integer_constant(nc->get_name(), identifier, &success);
							if (success) {
								return codegen.add_constant(constant);
							}
						}

						owner = owner->_owner;
					}
				} break;
				case GDScriptParser::IdentifierNode::STATIC_VARIABLE: {
					// Try static variables.
					GDScript *scr = codegen.script;
					while (scr) {
						if (scr->static_variables_indices.has(identifier)) {
							if (scr->static_variables_indices[identifier].getter != StringName() && scr->static_variables_indices[identifier].getter != codegen.function_name) {
								// Perform getter.
								GDScriptCodeGenerator::Address temp = codegen.add_temporary(scr->static_variables_indices[identifier].data_type);
								GDScriptCodeGenerator::Address class_addr(GDScriptCodeGenerator::Address::CLASS);
								Vector<GDScriptCodeGenerator::Address> args; // No argument needed.
								gen->write_call(temp, class_addr, scr->static_variables_indices[identifier].getter, args);
								return temp;
							} else {
								// No getter or inside getter: direct variable access.
								GDScriptCodeGenerator::Address temp = codegen.add_temporary(scr->static_variables_indices[identifier].data_type);
								GDScriptCodeGenerator::Address _class = codegen.add_constant(scr);
								int index = scr->static_variables_indices[identifier].index;
								gen->write_get_static_variable(temp, _class, index);
								return temp;
							}
						}
						scr = scr->base.ptr();
					}
				} break;

				// GLOBALS.
				case GDScriptParser::IdentifierNode::NATIVE_CLASS:
				case GDScriptParser::IdentifierNode::UNDEFINED_SOURCE: {
					// Try globals.
					if (GDScriptLanguage::get_singleton()->get_global_map().has(identifier)) {
						// If it's an autoload singleton, we postpone to load it at runtime.
						// This is so one autoload doesn't try to load another before it's compiled.
						HashMap<StringName, ProjectSettings::AutoloadInfo> autoloads(ProjectSettings::get_singleton()->get_autoload_list());
						if (autoloads.has(identifier) && autoloads[identifier].is_singleton) {
							GDScriptCodeGenerator::Address global = codegen.add_temporary(_gdtype_from_datatype(in->type_constraint, codegen.script));
							int idx = GDScriptLanguage::get_singleton()->get_global_map()[identifier];
							gen->write_store_global(global, idx);
							return global;
						} else {
							int idx = GDScriptLanguage::get_singleton()->get_global_map()[identifier];
							Variant global = GDScriptLanguage::get_singleton()->get_global_array()[idx];
							return codegen.add_constant(global);
						}
					}

					// Try global classes.
					if (ScriptServer::is_global_class(identifier)) {
						const GDScriptParser::ClassNode *class_node = codegen.class_node;
						while (class_node->outer) {
							class_node = class_node->outer;
						}

						Ref<Resource> res;

						if (class_node->identifier && class_node->identifier->name == identifier) {
							res = Ref<GDScript>(main_script);
						} else {
							String global_class_path = ScriptServer::get_global_class_path(identifier);
							if (ResourceLoader::get_resource_type(global_class_path) == "GDScript") {
								Error err = OK;
								// Should not need to pass p_owner since analyzer will already have done it.
								res = GDScriptCache::get_shallow_script(global_class_path, err);
								if (err != OK) {
									_set_error("Can't load global class " + String(identifier), p_expression);
									r_error = ERR_COMPILATION_FAILED;
									return GDScriptCodeGenerator::Address();
								}
							} else {
								res = ResourceLoader::load(global_class_path);
								if (res.is_null()) {
									_set_error("Can't load global class " + String(identifier) + ", cyclic reference?", p_expression);
									r_error = ERR_COMPILATION_FAILED;
									return GDScriptCodeGenerator::Address();
								}
							}
						}

						return codegen.add_constant(res);
					}

#ifdef TOOLS_ENABLED
					if (GDScriptLanguage::get_singleton()->get_named_globals_map().has(identifier)) {
						GDScriptCodeGenerator::Address global = codegen.add_temporary(); // TODO: Get type.
						gen->write_store_named_global(global, identifier);
						return global;
					}
#endif

				} break;
			}

			// Not found, error.
			_set_error("Identifier not found: " + String(identifier), p_expression);
			r_error = ERR_COMPILATION_FAILED;
			return GDScriptCodeGenerator::Address();
		} break;
		case GDScriptParser::Node::LITERAL: {
			// Return constant.
			const GDScriptParser::LiteralNode *cn = static_cast<const GDScriptParser::LiteralNode *>(p_expression);

			return codegen.add_constant(cn->value);
		} break;
		case GDScriptParser::Node::SELF: {
			//return constant
			if (codegen.function_node && codegen.function_node->is_static) {
				_set_error("'self' not present in static function.", p_expression);
				r_error = ERR_COMPILATION_FAILED;
				return GDScriptCodeGenerator::Address();
			}
			return GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::SELF);
		} break;
		case GDScriptParser::Node::ARRAY: {
			const GDScriptParser::ArrayNode *an = static_cast<const GDScriptParser::ArrayNode *>(p_expression);
			Vector<GDScriptCodeGenerator::Address> values;

			// Create the result temporary first since it's the last to be killed.
			GDScriptDataType array_type = _gdtype_from_datatype(an->type_constraint, codegen.script);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(array_type);

			for (GDScriptParser::ExpressionNode *expr : an->elements) {
				GDScriptCodeGenerator::Address val = _parse_expression(codegen, r_error, expr);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}
				values.push_back(val);
			}

			if (array_type.has_container_element_type(0)) {
				gen->write_construct_typed_array(result, array_type.get_container_element_type(0), values);
			} else {
				gen->write_construct_array(result, values);
			}

			for (int i = 0; i < values.size(); i++) {
				if (values[i].mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			}

			return result;
		} break;
		case GDScriptParser::Node::DICTIONARY: {
			const GDScriptParser::DictionaryNode *dn = static_cast<const GDScriptParser::DictionaryNode *>(p_expression);
			Vector<GDScriptCodeGenerator::Address> elements;

			// Create the result temporary first since it's the last to be killed.
			GDScriptDataType dict_type = _gdtype_from_datatype(dn->type_constraint, codegen.script);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(dict_type);

			for (const GDScriptParser::DictionaryNode::Pair &E : dn->elements) {
				// Key.
				GDScriptCodeGenerator::Address element;
				switch (dn->style) {
					case GDScriptParser::DictionaryNode::PYTHON_DICT:
						// Python-style: key is any expression.
						element = _parse_expression(codegen, r_error, E.key);
						if (r_error) {
							return GDScriptCodeGenerator::Address();
						}
						break;
					case GDScriptParser::DictionaryNode::LUA_TABLE:
						// Lua-style: key is an identifier interpreted as StringName.
						StringName key = E.key->reduced_value.operator StringName();
						element = codegen.add_constant(key);
						break;
				}

				elements.push_back(element);

				element = _parse_expression(codegen, r_error, E.value);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}

				elements.push_back(element);
			}

			if (dict_type.has_container_element_types()) {
				gen->write_construct_typed_dictionary(result, dict_type.get_container_element_type_or_variant(0), dict_type.get_container_element_type_or_variant(1), elements);
			} else {
				gen->write_construct_dictionary(result, elements);
			}

			for (int i = 0; i < elements.size(); i++) {
				if (elements[i].mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			}

			return result;
		} break;
		case GDScriptParser::Node::CAST: {
			const GDScriptParser::CastNode *cn = static_cast<const GDScriptParser::CastNode *>(p_expression);
			GDScriptDataType cast_type = _gdtype_from_datatype(cn->type_constraint, codegen.script, false);

			GDScriptCodeGenerator::Address result;
			if (cast_type.has_type()) {
				// Create temporary for result first since it will be deleted last.
				result = codegen.add_temporary(cast_type);

				GDScriptCodeGenerator::Address src = _parse_expression(codegen, r_error, cn->operand);

				gen->write_cast(result, src, cast_type);

				if (src.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			} else {
				result = _parse_expression(codegen, r_error, cn->operand);
			}

			return result;
		} break;
		case GDScriptParser::Node::CALL: {
			const GDScriptParser::CallNode *call = static_cast<const GDScriptParser::CallNode *>(p_expression);
#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
			if (call == codegen.borrowed_call) {
				codegen.borrowed_call = nullptr;
				return codegen.borrowed_result;
			}
#endif
			bool is_awaited = p_expression == awaited_node;
			GDScriptCodeGenerator::Address result;
			if (p_root) {
				result = GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::NIL);
			} else if (is_awaited) {
				// When called with await, we need to use an untyped temporary regardless of whether the base
				// class function is a coroutine, because an inherited class could return a function state object.
				result = codegen.add_temporary();
			} else {
				result = codegen.add_temporary(_gdtype_from_datatype(call->type_constraint, codegen.script));
			}

			Vector<GDScriptCodeGenerator::Address> arguments;
			for (uint32_t i = 0; i < call->arguments.size(); i++) {
				GDScriptCodeGenerator::Address arg = _parse_expression(codegen, r_error, call->arguments[i]);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}
				arguments.push_back(arg);
			}

			if (!call->is_super && call->callee->type == GDScriptParser::Node::IDENTIFIER && GDScriptParser::get_builtin_type(call->function_name) < Variant::VARIANT_MAX) {
				gen->write_construct(result, GDScriptParser::get_builtin_type(call->function_name), arguments);
			} else if (!call->is_super && call->callee->type == GDScriptParser::Node::IDENTIFIER && Variant::has_utility_function(call->function_name)) {
				// Variant utility function.
				gen->write_call_utility(result, call->function_name, arguments);
			} else if (!call->is_super && call->callee->type == GDScriptParser::Node::IDENTIFIER && GDScriptUtilityFunctions::function_exists(call->function_name)) {
				// GDScript utility function.
				gen->write_call_gdscript_utility(result, call->function_name, arguments);
			} else {
				// Regular function.
				const GDScriptParser::ExpressionNode *callee = call->callee;

				if (call->is_super) {
					// Super call.
					gen->write_super_call(result, call->function_name, arguments);
				} else {
					if (callee->type == GDScriptParser::Node::IDENTIFIER) {
						// Self function call.
						if (ClassDB::has_method(codegen.script->native->get_name(), call->function_name)) {
							// Native method, use faster path.
							GDScriptCodeGenerator::Address self;
							self.mode = GDScriptCodeGenerator::Address::SELF;
							const MethodBind *method = ClassDB::get_method(codegen.script->native->get_name(), call->function_name);

							if (_can_use_validate_call(method, arguments)) {
								// Exact arguments, use validated call.
								gen->write_call_method_bind_validated(result, self, method, arguments);
							} else {
								// Not exact arguments, but still can use method bind call.
								gen->write_call_method_bind(result, self, method, arguments);
							}
						} else if (call->is_static || codegen.is_static || (codegen.function_node && codegen.function_node->is_static) || call->function_name == "new") {
							GDScriptCodeGenerator::Address self;
							self.mode = GDScriptCodeGenerator::Address::CLASS;
							if (is_awaited) {
								gen->write_call_async(result, self, call->function_name, arguments);
							} else {
								gen->write_call(result, self, call->function_name, arguments);
							}
						} else {
							if (is_awaited) {
								gen->write_call_self_async(result, call->function_name, arguments);
							} else {
								gen->write_call_self(result, call->function_name, arguments);
							}
						}
					} else if (callee->type == GDScriptParser::Node::SUBSCRIPT) {
						const GDScriptParser::SubscriptNode *subscript = static_cast<const GDScriptParser::SubscriptNode *>(call->callee);

						if (subscript->is_attribute) {
							// May be static built-in method call.
							if (!call->is_super && subscript->base->type == GDScriptParser::Node::IDENTIFIER && GDScriptParser::get_builtin_type(static_cast<GDScriptParser::IdentifierNode *>(subscript->base)->name) < Variant::VARIANT_MAX) {
								gen->write_call_builtin_type_static(result, GDScriptParser::get_builtin_type(static_cast<GDScriptParser::IdentifierNode *>(subscript->base)->name), subscript->attribute->name, arguments);
							} else if (!call->is_super && subscript->base->type == GDScriptParser::Node::IDENTIFIER && call->function_name != SNAME("new") &&
									static_cast<GDScriptParser::IdentifierNode *>(subscript->base)->source == GDScriptParser::IdentifierNode::NATIVE_CLASS && !Engine::get_singleton()->has_singleton(static_cast<GDScriptParser::IdentifierNode *>(subscript->base)->name)) {
								// It's a static native method call.
								StringName class_name = static_cast<GDScriptParser::IdentifierNode *>(subscript->base)->name;
								const MethodBind *method = ClassDB::get_method(class_name, subscript->attribute->name);
								if (_can_use_validate_call(method, arguments)) {
									// Exact arguments, use validated call.
									gen->write_call_native_static_validated(result, method, arguments);
								} else {
									// Not exact arguments, use regular static call
									gen->write_call_native_static(result, class_name, subscript->attribute->name, arguments);
								}
							} else {
								GDScriptCodeGenerator::Address base = _parse_expression(codegen, r_error, subscript->base);
								if (r_error) {
									return GDScriptCodeGenerator::Address();
								}
								if (is_awaited) {
									gen->write_call_async(result, base, call->function_name, arguments);
								} else if (base.type.kind != GDScriptDataType::VARIANT && base.type.kind != GDScriptDataType::BUILTIN) {
									// Native method, use faster path.
									StringName class_name;
									if (base.type.kind == GDScriptDataType::NATIVE) {
										class_name = base.type.native_type;
									} else {
										class_name = base.type.native_type == StringName() ? base.type.script_type->get_instance_base_type() : base.type.native_type;
									}
									if (GDScriptAnalyzer::class_exists(class_name) && ClassDB::has_method(class_name, call->function_name)) {
										const MethodBind *method = ClassDB::get_method(class_name, call->function_name);
										if (_can_use_validate_call(method, arguments)) {
											// Exact arguments, use validated call.
											gen->write_call_method_bind_validated(result, base, method, arguments);
										} else {
											// Not exact arguments, but still can use method bind call.
											gen->write_call_method_bind(result, base, method, arguments);
										}
									} else {
										gen->write_call(result, base, call->function_name, arguments);
									}
								} else if (base.type.kind == GDScriptDataType::BUILTIN) {
									gen->write_call_builtin_type(result, base, base.type.builtin_type, call->function_name, arguments);
								} else {
									gen->write_call(result, base, call->function_name, arguments);
								}
								if (base.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
									gen->pop_temporary();
								}
							}
						} else {
							_set_error("Cannot call something that isn't a function.", call->callee);
							r_error = ERR_COMPILATION_FAILED;
							return GDScriptCodeGenerator::Address();
						}
					} else {
						_set_error("Compiler bug (please report): incorrect callee type in call node.", call->callee);
						r_error = ERR_COMPILATION_FAILED;
						return GDScriptCodeGenerator::Address();
					}
				}
			}

			for (int i = 0; i < arguments.size(); i++) {
				if (arguments[i].mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			}
			return result;
		} break;
		case GDScriptParser::Node::GET_NODE: {
			const GDScriptParser::GetNodeNode *get_node = static_cast<const GDScriptParser::GetNodeNode *>(p_expression);

			Vector<GDScriptCodeGenerator::Address> args;
			args.push_back(codegen.add_constant(NodePath(get_node->full_path)));

			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(get_node->type_constraint, codegen.script));

			const MethodBind *get_node_method = ClassDB::get_method("Node", "get_node");
			gen->write_call_method_bind_validated(result, GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::SELF), get_node_method, args);

			return result;
		} break;
		case GDScriptParser::Node::PRELOAD: {
			const GDScriptParser::PreloadNode *preload = static_cast<const GDScriptParser::PreloadNode *>(p_expression);

			// Add resource as constant.
			return codegen.add_constant(preload->resource);
		} break;
		case GDScriptParser::Node::AWAIT: {
			const GDScriptParser::AwaitNode *await = static_cast<const GDScriptParser::AwaitNode *>(p_expression);

			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(p_expression->type_constraint, codegen.script));
			GDScriptParser::ExpressionNode *previous_awaited_node = awaited_node;
			awaited_node = await->to_await;
			GDScriptCodeGenerator::Address argument = _parse_expression(codegen, r_error, await->to_await);
			awaited_node = previous_awaited_node;
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			gen->write_await(result, argument);

			if (argument.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			return result;
		} break;
		// Indexing operator.
		case GDScriptParser::Node::SUBSCRIPT: {
			const GDScriptParser::SubscriptNode *subscript = static_cast<const GDScriptParser::SubscriptNode *>(p_expression);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(subscript->type_constraint, codegen.script));

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
			if (const auto *snapshot = codegen.scalar_accesses.getptr(subscript)) {
				// Keep the original expression type and temporary lifetime.
				gen->write_assign(result, *snapshot);
				return result;
			}
#endif
			GDScriptCodeGenerator::Address base = _parse_expression(codegen, r_error, subscript->base);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			bool named = subscript->is_attribute;
			StringName name;
			GDScriptCodeGenerator::Address index;
			if (subscript->is_attribute) {
				if (subscript->base->type == GDScriptParser::Node::SELF && codegen.script) {
					GDScriptParser::IdentifierNode *identifier = subscript->attribute;
					HashMap<StringName, GDScript::MemberInfo>::Iterator MI = codegen.script->member_indices.find(identifier->name);

#ifdef DEBUG_ENABLED
					if (MI && MI->value.getter == codegen.function_name) {
						String n = identifier->name;
						_set_error("Must use '" + n + "' instead of 'self." + n + "' in getter.", identifier);
						r_error = ERR_COMPILATION_FAILED;
						return GDScriptCodeGenerator::Address();
					}
#endif

					if (MI && MI->value.getter == "") {
						// Remove result temp as we don't need it.
						gen->pop_temporary();
						// Faster than indexing self (as if no self. had been used).
						return GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::MEMBER, MI->value.index, _gdtype_from_datatype(subscript->type_constraint, codegen.script));
					}
				}

				name = subscript->attribute->name;
				named = true;
			} else {
				if (subscript->index->is_constant && subscript->index->reduced_value.get_type() == Variant::STRING_NAME) {
					// Also, somehow, named (speed up anyway).
					name = subscript->index->reduced_value;
					named = true;
				} else {
					// Regular indexing.
					index = _parse_expression(codegen, r_error, subscript->index);
					if (r_error) {
						return GDScriptCodeGenerator::Address();
					}
				}
			}

			if (named) {
				gen->write_get_named(result, name, base);
			} else {
				gen->write_get(result, index, base);
			}

			if (index.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}
			if (base.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			return result;
		} break;
		case GDScriptParser::Node::UNARY_OPERATOR: {
			const GDScriptParser::UnaryOpNode *unary = static_cast<const GDScriptParser::UnaryOpNode *>(p_expression);

			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(unary->type_constraint, codegen.script));

			GDScriptCodeGenerator::Address operand = _parse_expression(codegen, r_error, unary->operand);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			gen->write_unary_operator(result, unary->variant_op, operand);

			if (operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			return result;
		}
		case GDScriptParser::Node::BINARY_OPERATOR: {
			const GDScriptParser::BinaryOpNode *binary = static_cast<const GDScriptParser::BinaryOpNode *>(p_expression);

			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(binary->type_constraint, codegen.script));

			switch (binary->operation) {
				case GDScriptParser::BinaryOpNode::OP_LOGIC_AND: {
					// AND operator with early out on failure.
					GDScriptCodeGenerator::Address left_operand = _parse_expression(codegen, r_error, binary->left_operand);
					gen->write_and_left_operand(left_operand);
					GDScriptCodeGenerator::Address right_operand = _parse_expression(codegen, r_error, binary->right_operand);
					gen->write_and_right_operand(right_operand);

					gen->write_end_and(result);

					if (right_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					if (left_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
				} break;
				case GDScriptParser::BinaryOpNode::OP_LOGIC_OR: {
					// OR operator with early out on success.
					GDScriptCodeGenerator::Address left_operand = _parse_expression(codegen, r_error, binary->left_operand);
					gen->write_or_left_operand(left_operand);
					GDScriptCodeGenerator::Address right_operand = _parse_expression(codegen, r_error, binary->right_operand);
					gen->write_or_right_operand(right_operand);

					gen->write_end_or(result);

					if (right_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					if (left_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
				} break;
				default: {
#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
					// Two projected scalar reads have no intervening user code.
					// Read their pinned slots directly, but retain the original
					// result type and the reference pool's allocation order.
					using Address = GDScriptCodeGenerator::Address;
					if (binary->left_operand->type == GDScriptParser::Node::SUBSCRIPT && binary->right_operand->type == GDScriptParser::Node::SUBSCRIPT &&
							(binary->variant_op == Variant::OP_ADD || binary->variant_op == Variant::OP_SUBTRACT || binary->variant_op == Variant::OP_MULTIPLY)) {
						const Address *left = codegen.scalar_accesses.getptr(static_cast<const GDScriptParser::SubscriptNode *>(binary->left_operand));
						const Address *right = codegen.scalar_accesses.getptr(static_cast<const GDScriptParser::SubscriptNode *>(binary->right_operand));
						if (left && right && left->type.kind == GDScriptDataType::BUILTIN && right->type.kind == GDScriptDataType::BUILTIN &&
								left->type.builtin_type == right->type.builtin_type && (left->type.builtin_type == Variant::INT || left->type.builtin_type == Variant::FLOAT) &&
								_gdtype_from_datatype(binary->left_operand->type_constraint, codegen.script).kind == GDScriptDataType::VARIANT &&
								_gdtype_from_datatype(binary->right_operand->type_constraint, codegen.script).kind == GDScriptDataType::VARIANT) {
							// A skipped cleanup on a different path may leave a live
							// reference. Release it where the copy would overwrite it.
							gen->write_assign_null(codegen.add_temporary());
							gen->write_assign_null(codegen.add_temporary());
							// Keep the subscripts dynamic. A failed conversion can
							// leave a value with a different runtime type.
							gen->write_binary_operator(result, binary->variant_op, Address(Address::TEMPORARY, left->address), Address(Address::TEMPORARY, right->address));
							gen->pop_temporary();
							gen->pop_temporary();
							break;
						}
					}
#endif
					GDScriptCodeGenerator::Address left_operand = _parse_expression(codegen, r_error, binary->left_operand);
					GDScriptCodeGenerator::Address right_operand = _parse_expression(codegen, r_error, binary->right_operand);

					gen->write_binary_operator(result, binary->variant_op, left_operand, right_operand);

					if (right_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					if (left_operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
				}
			}
			return result;
		} break;
		case GDScriptParser::Node::TERNARY_OPERATOR: {
			// x IF a ELSE y operator with early out on failure.
			const GDScriptParser::TernaryOpNode *ternary = static_cast<const GDScriptParser::TernaryOpNode *>(p_expression);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(ternary->type_constraint, codegen.script));

			gen->write_start_ternary(result);

			GDScriptCodeGenerator::Address condition = _parse_expression(codegen, r_error, ternary->condition);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}
			gen->write_ternary_condition(condition);

			if (condition.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			GDScriptCodeGenerator::Address true_expr = _parse_expression(codegen, r_error, ternary->true_expr);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}
			gen->write_ternary_true_expr(true_expr);
			if (true_expr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			GDScriptCodeGenerator::Address false_expr = _parse_expression(codegen, r_error, ternary->false_expr);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}
			gen->write_ternary_false_expr(false_expr);
			if (false_expr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			gen->write_end_ternary();

			return result;
		} break;
		case GDScriptParser::Node::TYPE_TEST: {
			const GDScriptParser::TypeTestNode *type_test = static_cast<const GDScriptParser::TypeTestNode *>(p_expression);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(type_test->type_constraint, codegen.script));

			GDScriptCodeGenerator::Address operand = _parse_expression(codegen, r_error, type_test->operand);
			GDScriptDataType test_type = _gdtype_from_datatype(type_test->test_datatype, codegen.script, false);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			if (test_type.has_type()) {
				gen->write_type_test(result, operand, test_type);
			} else {
				gen->write_assign_true(result);
			}

			if (operand.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				gen->pop_temporary();
			}

			return result;
		} break;
		case GDScriptParser::Node::ASSIGNMENT: {
			const GDScriptParser::AssignmentNode *assignment = static_cast<const GDScriptParser::AssignmentNode *>(p_expression);

			if (assignment->assignee->type == GDScriptParser::Node::SUBSCRIPT) {
				// SET (chained) MODE!
				const GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(assignment->assignee);
#ifdef DEBUG_ENABLED
				if (subscript->is_attribute && subscript->base->type == GDScriptParser::Node::SELF && codegen.script) {
					HashMap<StringName, GDScript::MemberInfo>::Iterator MI = codegen.script->member_indices.find(subscript->attribute->name);
					if (MI && MI->value.setter == codegen.function_name) {
						String n = subscript->attribute->name;
						_set_error("Must use '" + n + "' instead of 'self." + n + "' in setter.", subscript);
						r_error = ERR_COMPILATION_FAILED;
						return GDScriptCodeGenerator::Address();
					}
				}
#endif
				/* Find chain of sets */

				StringName assign_class_member_property;

				GDScriptCodeGenerator::Address target_member_property;
				bool is_member_property = false;
				bool member_property_has_setter = false;
				bool member_property_is_in_setter = false;
				bool is_static = false;
				GDScriptCodeGenerator::Address static_var_class;
				int static_var_index = 0;
				GDScriptDataType static_var_data_type;
				StringName var_name;
				StringName member_property_setter_function;

				List<const GDScriptParser::SubscriptNode *> chain;

				{
					// Create get/set chain.
					const GDScriptParser::SubscriptNode *n = subscript;
					while (true) {
						chain.push_back(n);
						if (n->base->type != GDScriptParser::Node::SUBSCRIPT) {
							// Check for a property.
							if (n->base->type == GDScriptParser::Node::IDENTIFIER) {
								GDScriptParser::IdentifierNode *identifier = static_cast<GDScriptParser::IdentifierNode *>(n->base);
								var_name = identifier->name;
								if (_is_class_member_property(codegen, var_name)) {
									assign_class_member_property = var_name;
								} else if (!_is_local_or_parameter(codegen, var_name)) {
									if (codegen.script->member_indices.has(var_name)) {
										is_member_property = true;
										is_static = false;
										const GDScript::MemberInfo &minfo = codegen.script->member_indices[var_name];
										member_property_setter_function = minfo.setter;
										member_property_has_setter = member_property_setter_function != StringName();
										member_property_is_in_setter = member_property_has_setter && member_property_setter_function == codegen.function_name;
										target_member_property.mode = GDScriptCodeGenerator::Address::MEMBER;
										target_member_property.address = minfo.index;
										target_member_property.type = minfo.data_type;
									} else {
										// Try static variables.
										GDScript *scr = codegen.script;
										while (scr) {
											if (scr->static_variables_indices.has(var_name)) {
												is_member_property = true;
												is_static = true;
												const GDScript::MemberInfo &minfo = scr->static_variables_indices[var_name];
												member_property_setter_function = minfo.setter;
												member_property_has_setter = member_property_setter_function != StringName();
												member_property_is_in_setter = member_property_has_setter && member_property_setter_function == codegen.function_name;
												static_var_class = codegen.add_constant(scr);
												static_var_index = minfo.index;
												static_var_data_type = minfo.data_type;
												break;
											}
											scr = scr->base.ptr();
										}
									}
								}
							}
							break;
						}
						n = static_cast<const GDScriptParser::SubscriptNode *>(n->base);
					}
				}

				/* Chain of gets */

				// Get at (potential) root stack pos, so it can be returned.
				GDScriptCodeGenerator::Address base = _parse_expression(codegen, r_error, chain.back()->get()->base);
				const bool base_known_type = base.type.has_type();
				const bool base_is_shared = Variant::is_type_shared(base.type.builtin_type);

				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}

				GDScriptCodeGenerator::Address prev_base = base;

				// In case the base has a setter, don't use the address directly, as we want to call that setter.
				// So use a temp value instead and call the setter at the end.
				GDScriptCodeGenerator::Address base_temp;
				if ((!base_known_type || !base_is_shared) && base.mode == GDScriptCodeGenerator::Address::MEMBER && member_property_has_setter && !member_property_is_in_setter) {
					base_temp = codegen.add_temporary(base.type);
					gen->write_assign(base_temp, base);
					prev_base = base_temp;
				}

				struct ChainInfo {
					bool is_named = false;
					GDScriptCodeGenerator::Address base;
					GDScriptCodeGenerator::Address key;
					StringName name;
				};

				List<ChainInfo> set_chain;

				for (List<const GDScriptParser::SubscriptNode *>::Element *E = chain.back(); E; E = E->prev()) {
					if (E == chain.front()) {
						// Skip the main subscript, since we'll assign to that.
						break;
					}
					const GDScriptParser::SubscriptNode *subscript_elem = E->get();
					GDScriptCodeGenerator::Address value = codegen.add_temporary(_gdtype_from_datatype(subscript_elem->type_constraint, codegen.script));
					GDScriptCodeGenerator::Address key;
					StringName name;

					if (subscript_elem->is_attribute) {
						name = subscript_elem->attribute->name;
						gen->write_get_named(value, name, prev_base);
					} else {
						key = _parse_expression(codegen, r_error, subscript_elem->index);
						if (r_error) {
							return GDScriptCodeGenerator::Address();
						}
						gen->write_get(value, key, prev_base);
					}

					// Store base and key for setting it back later.
					set_chain.push_front({ subscript_elem->is_attribute, prev_base, key, name }); // Push to front to invert the list.
					prev_base = value;
				}

				// Get value to assign.
				GDScriptCodeGenerator::Address assigned = _parse_expression(codegen, r_error, assignment->assigned_value);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}
				// Get the key if needed.
				GDScriptCodeGenerator::Address key;
				StringName name;
				if (subscript->is_attribute) {
					name = subscript->attribute->name;
				} else {
					key = _parse_expression(codegen, r_error, subscript->index);
					if (r_error) {
						return GDScriptCodeGenerator::Address();
					}
				}

				// Evaluate the RHS and index exactly once, before the read-modify-write.
				const bool added_in_place = !subscript->is_attribute && !assignment->use_conversion_assign &&
						assignment->operation == GDScriptParser::AssignmentNode::OP_ADDITION &&
						gen->try_write_add_indexed(prev_base, key, assigned);
				if (!added_in_place && assignment->operation != GDScriptParser::AssignmentNode::OP_NONE) {
					GDScriptCodeGenerator::Address op_result = codegen.add_temporary(_gdtype_from_datatype(assignment->type_constraint, codegen.script));
					GDScriptCodeGenerator::Address value = codegen.add_temporary(_gdtype_from_datatype(subscript->type_constraint, codegen.script));
#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
					// Keep the normal RHS, operation and temporary order. Only
					// the container access itself changes to a slot copy.
					if (const auto *slot = codegen.scalar_accesses.getptr(subscript)) {
						gen->write_assign(value, *slot);
					} else
#endif
					if (subscript->is_attribute) {
						gen->write_get_named(value, name, prev_base);
					} else {
						gen->write_get(value, key, prev_base);
					}
					gen->write_binary_operator(op_result, assignment->variant_op, value, assigned);
					gen->pop_temporary();
					if (assigned.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					assigned = op_result;
				}

				// Perform assignment.
#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
				if (const auto *slot = codegen.scalar_accesses.getptr(subscript)) {
					gen->write_assign(*slot, assigned);
				} else
#endif
				if (subscript->is_attribute) {
					gen->write_set_named(prev_base, name, assigned);
				} else if (!added_in_place) {
					gen->write_set(prev_base, key, assigned);
				}
				if (key.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
				if (assigned.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}

				assigned = prev_base;

				// Set back the values into their bases.
				for (const ChainInfo &info : set_chain) {
					bool known_type = assigned.type.has_type();
					bool is_shared = Variant::is_type_shared(assigned.type.builtin_type);

					if (!known_type || !is_shared) {
						if (!known_type) {
							// Jump shared values since they are already updated in-place.
							gen->write_jump_if_shared(assigned);
						}
						if (!info.is_named) {
							gen->write_set(info.base, info.key, assigned);
						} else {
							gen->write_set_named(info.base, info.name, assigned);
						}
						if (!known_type) {
							gen->write_end_jump_if_shared();
						}
					}
					if (!info.is_named && info.key.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					if (assigned.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					assigned = info.base;
				}

				bool known_type = assigned.type.has_type();
				bool is_shared = Variant::is_type_shared(assigned.type.builtin_type);

				if (!known_type || !is_shared) {
					// If this is a class member property, also assign to it.
					// This allow things like: position.x += 2.0
					if (assign_class_member_property != StringName()) {
						if (!known_type) {
							gen->write_jump_if_shared(assigned);
						}
						gen->write_set_member(assigned, assign_class_member_property);
						if (!known_type) {
							gen->write_end_jump_if_shared();
						}
					} else if (is_member_property) {
						// Same as above but for script members.
						if (!known_type) {
							gen->write_jump_if_shared(assigned);
						}
						if (member_property_has_setter && !member_property_is_in_setter) {
							Vector<GDScriptCodeGenerator::Address> args;
							args.push_back(assigned);
							GDScriptCodeGenerator::Address call_base = is_static ? GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::CLASS) : GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::SELF);
							gen->write_call(GDScriptCodeGenerator::Address(), call_base, member_property_setter_function, args);
						} else if (is_static) {
							GDScriptCodeGenerator::Address temp = codegen.add_temporary(static_var_data_type);
							gen->write_assign(temp, assigned);
							gen->write_set_static_variable(temp, static_var_class, static_var_index);
							gen->pop_temporary();
						} else {
							gen->write_assign(target_member_property, assigned);
						}
						if (!known_type) {
							gen->write_end_jump_if_shared();
						}
					}
				} else if (base_temp.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					if (!base_known_type) {
						gen->write_jump_if_shared(base);
					}
					// Save the temp value back to the base by calling its setter.
					gen->write_call(GDScriptCodeGenerator::Address(), base, member_property_setter_function, { assigned });
					if (!base_known_type) {
						gen->write_end_jump_if_shared();
					}
				}

				if (assigned.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			} else if (assignment->assignee->type == GDScriptParser::Node::IDENTIFIER && _is_class_member_property(codegen, static_cast<GDScriptParser::IdentifierNode *>(assignment->assignee)->name)) {
				// Assignment to member property.
				GDScriptCodeGenerator::Address assigned_value = _parse_expression(codegen, r_error, assignment->assigned_value);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}

				GDScriptCodeGenerator::Address to_assign = assigned_value;
				bool has_operation = assignment->operation != GDScriptParser::AssignmentNode::OP_NONE;

				StringName name = static_cast<GDScriptParser::IdentifierNode *>(assignment->assignee)->name;

				if (has_operation) {
					GDScriptCodeGenerator::Address op_result = codegen.add_temporary(_gdtype_from_datatype(assignment->type_constraint, codegen.script));
					GDScriptCodeGenerator::Address member = codegen.add_temporary(_gdtype_from_datatype(assignment->assignee->type_constraint, codegen.script));
					gen->write_get_member(member, name);
					gen->write_binary_operator(op_result, assignment->variant_op, member, assigned_value);
					gen->pop_temporary(); // Pop member temp.
					to_assign = op_result;
				}

				gen->write_set_member(to_assign, name);

				if (to_assign.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary(); // Pop the assigned expression or the temp result if it has operation.
				}
				if (has_operation && assigned_value.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary(); // Pop the assigned expression if not done before.
				}
			} else {
				// Regular assignment.
				if (assignment->assignee->type != GDScriptParser::Node::IDENTIFIER) {
					_set_error("Compiler bug (please report): Expected the assignee to be an identifier here.", assignment->assignee);
					r_error = ERR_COMPILATION_FAILED;
					return GDScriptCodeGenerator::Address();
				}
				GDScriptCodeGenerator::Address member;
				bool is_member = false;
				bool has_setter = false;
				bool is_in_setter = false;
				bool is_static = false;
				GDScriptCodeGenerator::Address static_var_class;
				int static_var_index = 0;
				GDScriptDataType static_var_data_type;
				StringName var_name;
				StringName setter_function;
				var_name = static_cast<const GDScriptParser::IdentifierNode *>(assignment->assignee)->name;
				if (!_is_local_or_parameter(codegen, var_name)) {
					if (codegen.script->member_indices.has(var_name)) {
						is_member = true;
						is_static = false;
						GDScript::MemberInfo &minfo = codegen.script->member_indices[var_name];
						setter_function = minfo.setter;
						has_setter = setter_function != StringName();
						is_in_setter = has_setter && setter_function == codegen.function_name;
						member.mode = GDScriptCodeGenerator::Address::MEMBER;
						member.address = minfo.index;
						member.type = minfo.data_type;
					} else {
						// Try static variables.
						GDScript *scr = codegen.script;
						while (scr) {
							if (scr->static_variables_indices.has(var_name)) {
								is_member = true;
								is_static = true;
								GDScript::MemberInfo &minfo = scr->static_variables_indices[var_name];
								setter_function = minfo.setter;
								has_setter = setter_function != StringName();
								is_in_setter = has_setter && setter_function == codegen.function_name;
								static_var_class = codegen.add_constant(scr);
								static_var_index = minfo.index;
								static_var_data_type = minfo.data_type;
								break;
							}
							scr = scr->base.ptr();
						}
					}
				}

				GDScriptCodeGenerator::Address target;
				if (is_member) {
					target = member; // _parse_expression could call its getter, but we want to know the actual address
				} else {
					target = _parse_expression(codegen, r_error, assignment->assignee);
					if (r_error) {
						return GDScriptCodeGenerator::Address();
					}
				}

				if (_try_add_scaled_vector3(codegen, target, assignment)) {
					return GDScriptCodeGenerator::Address();
				}

				GDScriptCodeGenerator::Address assigned_value = _parse_expression(codegen, r_error, assignment->assigned_value);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}

				GDScriptCodeGenerator::Address to_assign;
				bool has_operation = assignment->operation != GDScriptParser::AssignmentNode::OP_NONE;
				// The validated vector add/subtract evaluators read both operands
				// before storing their same-type result. A local has no setter.
				if (has_operation && !assignment->use_conversion_assign &&
						target.mode == GDScriptCodeGenerator::Address::LOCAL_VARIABLE &&
						target.type.kind == GDScriptDataType::BUILTIN && assigned_value.type.kind == GDScriptDataType::BUILTIN &&
						target.type.builtin_type == assigned_value.type.builtin_type &&
						(target.type.builtin_type == Variant::VECTOR2 || target.type.builtin_type == Variant::VECTOR3 || target.type.builtin_type == Variant::VECTOR4) &&
						(assignment->variant_op == Variant::OP_ADD || assignment->variant_op == Variant::OP_SUBTRACT)) {
					gen->write_binary_operator(target, assignment->variant_op, target, assigned_value);
					if (assigned_value.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
					return GDScriptCodeGenerator::Address();
				}

				if (has_operation) {
					// Perform operation.
					GDScriptCodeGenerator::Address op_result = codegen.add_temporary(_gdtype_from_datatype(assignment->type_constraint, codegen.script));
					GDScriptCodeGenerator::Address og_value = _parse_expression(codegen, r_error, assignment->assignee);
					gen->write_binary_operator(op_result, assignment->variant_op, og_value, assigned_value);
					to_assign = op_result;

					if (og_value.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						gen->pop_temporary();
					}
				} else {
					to_assign = assigned_value;
				}

				if (has_setter && !is_in_setter) {
					// Call setter.
					Vector<GDScriptCodeGenerator::Address> args;
					args.push_back(to_assign);
					GDScriptCodeGenerator::Address call_base = is_static ? GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::CLASS) : GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::SELF);
					gen->write_call(GDScriptCodeGenerator::Address(), call_base, setter_function, args);
				} else if (is_static) {
					GDScriptCodeGenerator::Address temp = codegen.add_temporary(static_var_data_type);
					if (assignment->use_conversion_assign) {
						gen->write_assign_with_conversion(temp, to_assign);
					} else {
						gen->write_assign(temp, to_assign);
					}
					gen->write_set_static_variable(temp, static_var_class, static_var_index);
					gen->pop_temporary();
				} else {
					// Just assign.
					if (assignment->use_conversion_assign) {
						gen->write_assign_with_conversion(target, to_assign);
					} else {
						gen->write_assign(target, to_assign);
					}
				}

				if (to_assign.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary(); // Pop assigned value or temp operation result.
				}
				if (has_operation && assigned_value.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary(); // Pop assigned value if not done before.
				}
				if (target.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary(); // Pop the target to assignment.
				}
			}
			return GDScriptCodeGenerator::Address(); // Assignment does not return a value.
		} break;
		case GDScriptParser::Node::LAMBDA: {
			const GDScriptParser::LambdaNode *lambda = static_cast<const GDScriptParser::LambdaNode *>(p_expression);
			GDScriptCodeGenerator::Address result = codegen.add_temporary(_gdtype_from_datatype(lambda->type_constraint, codegen.script));

			Vector<GDScriptCodeGenerator::Address> captures;
			captures.resize(lambda->captures.size());
			for (uint32_t i = 0; i < lambda->captures.size(); i++) {
				captures.write[i] = _parse_expression(codegen, r_error, lambda->captures[i]);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}
			}

			GDScriptFunction *function = _parse_function(r_error, codegen.script, codegen.class_node, lambda->function, false, true);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			codegen.script->lambda_info.insert(function, { (int)lambda->captures.size(), lambda->use_self });
			gen->write_lambda(result, function, captures, lambda->use_self);

			for (int i = 0; i < captures.size(); i++) {
				if (captures[i].mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					gen->pop_temporary();
				}
			}

			return result;
		} break;
		default: {
			_set_error("Compiler bug (please report): Unexpected node in parse tree while parsing expression.", p_expression); // Unreachable code.
			r_error = ERR_COMPILATION_FAILED;
			return GDScriptCodeGenerator::Address();
		} break;
	}
}

GDScriptCodeGenerator::Address GDScriptCompiler::_parse_match_pattern(CodeGen &codegen, Error &r_error, const GDScriptParser::PatternNode *p_pattern, const GDScriptCodeGenerator::Address &p_value_addr, const GDScriptCodeGenerator::Address &p_type_addr, const GDScriptCodeGenerator::Address &p_previous_test, bool p_is_first, bool p_is_nested) {
	switch (p_pattern->pattern_type) {
		case GDScriptParser::PatternNode::PT_LITERAL: {
			if (p_is_nested) {
				codegen.generator->write_and_left_operand(p_previous_test);
			} else if (!p_is_first) {
				codegen.generator->write_or_left_operand(p_previous_test);
			}

			// Get literal type into constant map.
			Variant::Type literal_type = p_pattern->literal->value.get_type();
			GDScriptCodeGenerator::Address literal_type_addr = codegen.add_constant(literal_type);

			// Equality is always a boolean.
			GDScriptDataType equality_type;
			equality_type.kind = GDScriptDataType::BUILTIN;
			equality_type.builtin_type = Variant::BOOL;

			// Check type equality.
			GDScriptCodeGenerator::Address type_equality_addr = codegen.add_temporary(equality_type);
			codegen.generator->write_binary_operator(type_equality_addr, Variant::OP_EQUAL, p_type_addr, literal_type_addr);

			if (literal_type == Variant::STRING) {
				GDScriptCodeGenerator::Address type_stringname_addr = codegen.add_constant(Variant::STRING_NAME);

				// Check StringName <-> String type equality.
				GDScriptCodeGenerator::Address tmp_comp_addr = codegen.add_temporary(equality_type);

				codegen.generator->write_binary_operator(tmp_comp_addr, Variant::OP_EQUAL, p_type_addr, type_stringname_addr);
				codegen.generator->write_binary_operator(type_equality_addr, Variant::OP_OR, type_equality_addr, tmp_comp_addr);

				codegen.generator->pop_temporary(); // Remove tmp_comp_addr from stack.
			} else if (literal_type == Variant::STRING_NAME) {
				GDScriptCodeGenerator::Address type_string_addr = codegen.add_constant(Variant::STRING);

				// Check String <-> StringName type equality.
				GDScriptCodeGenerator::Address tmp_comp_addr = codegen.add_temporary(equality_type);

				codegen.generator->write_binary_operator(tmp_comp_addr, Variant::OP_EQUAL, p_type_addr, type_string_addr);
				codegen.generator->write_binary_operator(type_equality_addr, Variant::OP_OR, type_equality_addr, tmp_comp_addr);

				codegen.generator->pop_temporary(); // Remove tmp_comp_addr from stack.
			}

			codegen.generator->write_and_left_operand(type_equality_addr);

			// Get literal.
			GDScriptCodeGenerator::Address literal_addr = _parse_expression(codegen, r_error, p_pattern->literal);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			// Check value equality.
			GDScriptCodeGenerator::Address equality_addr = codegen.add_temporary(equality_type);
			codegen.generator->write_binary_operator(equality_addr, Variant::OP_EQUAL, p_value_addr, literal_addr);
			codegen.generator->write_and_right_operand(equality_addr);

			// AND both together (reuse temporary location).
			codegen.generator->write_end_and(type_equality_addr);

			codegen.generator->pop_temporary(); // Remove equality_addr from stack.

			if (literal_addr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				codegen.generator->pop_temporary();
			}

			// If this isn't the first, we need to OR with the previous pattern. If it's nested, we use AND instead.
			if (p_is_nested) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_and_right_operand(type_equality_addr);
				codegen.generator->write_end_and(p_previous_test);
			} else if (!p_is_first) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_or_right_operand(type_equality_addr);
				codegen.generator->write_end_or(p_previous_test);
			} else {
				// Just assign this value to the accumulator temporary.
				codegen.generator->write_assign(p_previous_test, type_equality_addr);
			}
			codegen.generator->pop_temporary(); // Remove type_equality_addr.

			return p_previous_test;
		} break;
		case GDScriptParser::PatternNode::PT_EXPRESSION: {
			if (p_is_nested) {
				codegen.generator->write_and_left_operand(p_previous_test);
			} else if (!p_is_first) {
				codegen.generator->write_or_left_operand(p_previous_test);
			}

			GDScriptCodeGenerator::Address type_string_addr = codegen.add_constant(Variant::STRING);
			GDScriptCodeGenerator::Address type_stringname_addr = codegen.add_constant(Variant::STRING_NAME);

			// Equality is always a boolean.
			GDScriptDataType equality_type;
			equality_type.kind = GDScriptDataType::BUILTIN;
			equality_type.builtin_type = Variant::BOOL;

			// Create the result temps first since it's the last to go away.
			GDScriptCodeGenerator::Address result_addr = codegen.add_temporary(equality_type);
			GDScriptCodeGenerator::Address equality_test_addr = codegen.add_temporary(equality_type);
			GDScriptCodeGenerator::Address stringy_comp_addr = codegen.add_temporary(equality_type);
			GDScriptCodeGenerator::Address stringy_comp_addr_2 = codegen.add_temporary(equality_type);
			GDScriptCodeGenerator::Address expr_type_addr = codegen.add_temporary();

			// Evaluate expression.
			GDScriptCodeGenerator::Address expr_addr;
			expr_addr = _parse_expression(codegen, r_error, p_pattern->expression);
			if (r_error) {
				return GDScriptCodeGenerator::Address();
			}

			// Evaluate expression type.
			Vector<GDScriptCodeGenerator::Address> typeof_args;
			typeof_args.push_back(expr_addr);
			codegen.generator->write_call_utility(expr_type_addr, "typeof", typeof_args);

			// Check type equality.
			codegen.generator->write_binary_operator(result_addr, Variant::OP_EQUAL, p_type_addr, expr_type_addr);

			// Check for String <-> StringName comparison.
			codegen.generator->write_binary_operator(stringy_comp_addr, Variant::OP_EQUAL, p_type_addr, type_string_addr);
			codegen.generator->write_binary_operator(stringy_comp_addr_2, Variant::OP_EQUAL, expr_type_addr, type_stringname_addr);
			codegen.generator->write_binary_operator(stringy_comp_addr, Variant::OP_AND, stringy_comp_addr, stringy_comp_addr_2);
			codegen.generator->write_binary_operator(result_addr, Variant::OP_OR, result_addr, stringy_comp_addr);

			// Check for StringName <-> String comparison.
			codegen.generator->write_binary_operator(stringy_comp_addr, Variant::OP_EQUAL, p_type_addr, type_stringname_addr);
			codegen.generator->write_binary_operator(stringy_comp_addr_2, Variant::OP_EQUAL, expr_type_addr, type_string_addr);
			codegen.generator->write_binary_operator(stringy_comp_addr, Variant::OP_AND, stringy_comp_addr, stringy_comp_addr_2);
			codegen.generator->write_binary_operator(result_addr, Variant::OP_OR, result_addr, stringy_comp_addr);

			codegen.generator->pop_temporary(); // Remove expr_type_addr from stack.
			codegen.generator->pop_temporary(); // Remove stringy_comp_addr_2 from stack.
			codegen.generator->pop_temporary(); // Remove stringy_comp_addr from stack.

			codegen.generator->write_and_left_operand(result_addr);

			// Check value equality.
			codegen.generator->write_binary_operator(equality_test_addr, Variant::OP_EQUAL, p_value_addr, expr_addr);
			codegen.generator->write_and_right_operand(equality_test_addr);

			// AND both type and value equality.
			codegen.generator->write_end_and(result_addr);

			// We don't need the expression temporary anymore.
			if (expr_addr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				codegen.generator->pop_temporary();
			}
			codegen.generator->pop_temporary(); // Remove equality_test_addr from stack.

			// If this isn't the first, we need to OR with the previous pattern. If it's nested, we use AND instead.
			if (p_is_nested) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_and_right_operand(result_addr);
				codegen.generator->write_end_and(p_previous_test);
			} else if (!p_is_first) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_or_right_operand(result_addr);
				codegen.generator->write_end_or(p_previous_test);
			} else {
				// Just assign this value to the accumulator temporary.
				codegen.generator->write_assign(p_previous_test, result_addr);
			}
			codegen.generator->pop_temporary(); // Remove temp result addr.

			return p_previous_test;
		} break;
		case GDScriptParser::PatternNode::PT_ARRAY: {
			if (p_is_nested) {
				codegen.generator->write_and_left_operand(p_previous_test);
			} else if (!p_is_first) {
				codegen.generator->write_or_left_operand(p_previous_test);
			}
			// Get array type into constant map.
			GDScriptCodeGenerator::Address array_type_addr = codegen.add_constant((int)Variant::ARRAY);

			// Equality is always a boolean.
			GDScriptDataType temp_type;
			temp_type.kind = GDScriptDataType::BUILTIN;
			temp_type.builtin_type = Variant::BOOL;

			// Check type equality.
			GDScriptCodeGenerator::Address result_addr = codegen.add_temporary(temp_type);
			codegen.generator->write_binary_operator(result_addr, Variant::OP_EQUAL, p_type_addr, array_type_addr);
			codegen.generator->write_and_left_operand(result_addr);

			// Store pattern length in constant map.
			GDScriptCodeGenerator::Address array_length_addr = codegen.add_constant(p_pattern->rest_used ? p_pattern->array.size() - 1 : p_pattern->array.size());

			// Get value length.
			temp_type.builtin_type = Variant::INT;
			GDScriptCodeGenerator::Address value_length_addr = codegen.add_temporary(temp_type);
			Vector<GDScriptCodeGenerator::Address> len_args;
			len_args.push_back(p_value_addr);
			codegen.generator->write_call_gdscript_utility(value_length_addr, "len", len_args);

			// Test length compatibility.
			temp_type.builtin_type = Variant::BOOL;
			GDScriptCodeGenerator::Address length_compat_addr = codegen.add_temporary(temp_type);
			codegen.generator->write_binary_operator(length_compat_addr, p_pattern->rest_used ? Variant::OP_GREATER_EQUAL : Variant::OP_EQUAL, value_length_addr, array_length_addr);
			codegen.generator->write_and_right_operand(length_compat_addr);

			// AND type and length check.
			codegen.generator->write_end_and(result_addr);

			// Remove length temporaries.
			codegen.generator->pop_temporary();
			codegen.generator->pop_temporary();

			// Create temporaries outside the loop so they can be reused.
			GDScriptCodeGenerator::Address element_addr = codegen.add_temporary();
			GDScriptCodeGenerator::Address element_type_addr = codegen.add_temporary();

			// Evaluate element by element.
			for (uint32_t i = 0; i < p_pattern->array.size(); i++) {
				if (p_pattern->array[i]->pattern_type == GDScriptParser::PatternNode::PT_REST) {
					// Don't want to access an extra element of the user array.
					break;
				}

				// Use AND here too, as we don't want to be checking elements if previous test failed (which means this might be an invalid get).
				codegen.generator->write_and_left_operand(result_addr);

				// Add index to constant map.
				GDScriptCodeGenerator::Address index_addr = codegen.add_constant(i);

				// Get the actual element from the user-sent array.
				codegen.generator->write_get(element_addr, index_addr, p_value_addr);

				// Also get type of element.
				Vector<GDScriptCodeGenerator::Address> typeof_args;
				typeof_args.push_back(element_addr);
				codegen.generator->write_call_utility(element_type_addr, "typeof", typeof_args);

				// Try the pattern inside the element.
				result_addr = _parse_match_pattern(codegen, r_error, p_pattern->array[i], element_addr, element_type_addr, result_addr, false, true);
				if (r_error != OK) {
					return GDScriptCodeGenerator::Address();
				}

				codegen.generator->write_and_right_operand(result_addr);
				codegen.generator->write_end_and(result_addr);
			}
			// Remove element temporaries.
			codegen.generator->pop_temporary();
			codegen.generator->pop_temporary();

			// If this isn't the first, we need to OR with the previous pattern. If it's nested, we use AND instead.
			if (p_is_nested) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_and_right_operand(result_addr);
				codegen.generator->write_end_and(p_previous_test);
			} else if (!p_is_first) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_or_right_operand(result_addr);
				codegen.generator->write_end_or(p_previous_test);
			} else {
				// Just assign this value to the accumulator temporary.
				codegen.generator->write_assign(p_previous_test, result_addr);
			}
			codegen.generator->pop_temporary(); // Remove temp result addr.

			return p_previous_test;
		} break;
		case GDScriptParser::PatternNode::PT_DICTIONARY: {
			if (p_is_nested) {
				codegen.generator->write_and_left_operand(p_previous_test);
			} else if (!p_is_first) {
				codegen.generator->write_or_left_operand(p_previous_test);
			}
			// Get dictionary type into constant map.
			GDScriptCodeGenerator::Address dict_type_addr = codegen.add_constant((int)Variant::DICTIONARY);

			// Equality is always a boolean.
			GDScriptDataType temp_type;
			temp_type.kind = GDScriptDataType::BUILTIN;
			temp_type.builtin_type = Variant::BOOL;

			// Check type equality.
			GDScriptCodeGenerator::Address result_addr = codegen.add_temporary(temp_type);
			codegen.generator->write_binary_operator(result_addr, Variant::OP_EQUAL, p_type_addr, dict_type_addr);
			codegen.generator->write_and_left_operand(result_addr);

			// Store pattern length in constant map.
			GDScriptCodeGenerator::Address dict_length_addr = codegen.add_constant(p_pattern->rest_used ? p_pattern->dictionary.size() - 1 : p_pattern->dictionary.size());

			// Get user's dictionary length.
			temp_type.builtin_type = Variant::INT;
			GDScriptCodeGenerator::Address value_length_addr = codegen.add_temporary(temp_type);
			Vector<GDScriptCodeGenerator::Address> func_args;
			func_args.push_back(p_value_addr);
			codegen.generator->write_call_gdscript_utility(value_length_addr, "len", func_args);

			// Test length compatibility.
			temp_type.builtin_type = Variant::BOOL;
			GDScriptCodeGenerator::Address length_compat_addr = codegen.add_temporary(temp_type);
			codegen.generator->write_binary_operator(length_compat_addr, p_pattern->rest_used ? Variant::OP_GREATER_EQUAL : Variant::OP_EQUAL, value_length_addr, dict_length_addr);
			codegen.generator->write_and_right_operand(length_compat_addr);

			// AND type and length check.
			codegen.generator->write_end_and(result_addr);

			// Remove length temporaries.
			codegen.generator->pop_temporary();
			codegen.generator->pop_temporary();

			// Create temporaries outside the loop so they can be reused.
			GDScriptCodeGenerator::Address element_addr = codegen.add_temporary();
			GDScriptCodeGenerator::Address element_type_addr = codegen.add_temporary();

			// Evaluate element by element.
			for (const GDScriptParser::PatternNode::Pair &element : p_pattern->dictionary) {
				if (element.value_pattern && element.value_pattern->pattern_type == GDScriptParser::PatternNode::PT_REST) {
					// Ignore rest pattern.
					break;
				}

				// Use AND here too, as we don't want to be checking elements if previous test failed (which means this might be an invalid get).
				codegen.generator->write_and_left_operand(result_addr);

				// Get the pattern key.
				GDScriptCodeGenerator::Address pattern_key_addr = _parse_expression(codegen, r_error, element.key);
				if (r_error) {
					return GDScriptCodeGenerator::Address();
				}

				// Check if pattern key exists in user's dictionary. This will be AND-ed with next result.
				func_args.clear();
				func_args.push_back(pattern_key_addr);
				codegen.generator->write_call(result_addr, p_value_addr, "has", func_args);

				if (element.value_pattern != nullptr) {
					// Use AND here too, as we don't want to be checking elements if previous test failed (which means this might be an invalid get).
					codegen.generator->write_and_left_operand(result_addr);

					// Get actual value from user dictionary.
					codegen.generator->write_get(element_addr, pattern_key_addr, p_value_addr);

					// Also get type of value.
					func_args.clear();
					func_args.push_back(element_addr);
					codegen.generator->write_call_utility(element_type_addr, "typeof", func_args);

					// Try the pattern inside the value.
					result_addr = _parse_match_pattern(codegen, r_error, element.value_pattern, element_addr, element_type_addr, result_addr, false, true);
					if (r_error != OK) {
						return GDScriptCodeGenerator::Address();
					}
					codegen.generator->write_and_right_operand(result_addr);
					codegen.generator->write_end_and(result_addr);
				}

				codegen.generator->write_and_right_operand(result_addr);
				codegen.generator->write_end_and(result_addr);

				// Remove pattern key temporary.
				if (pattern_key_addr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
			}

			// Remove element temporaries.
			codegen.generator->pop_temporary();
			codegen.generator->pop_temporary();

			// If this isn't the first, we need to OR with the previous pattern. If it's nested, we use AND instead.
			if (p_is_nested) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_and_right_operand(result_addr);
				codegen.generator->write_end_and(p_previous_test);
			} else if (!p_is_first) {
				// Use the previous value as target, since we only need one temporary variable.
				codegen.generator->write_or_right_operand(result_addr);
				codegen.generator->write_end_or(p_previous_test);
			} else {
				// Just assign this value to the accumulator temporary.
				codegen.generator->write_assign(p_previous_test, result_addr);
			}
			codegen.generator->pop_temporary(); // Remove temp result addr.

			return p_previous_test;
		} break;
		case GDScriptParser::PatternNode::PT_REST:
			// Do nothing.
			return p_previous_test;
			break;
		case GDScriptParser::PatternNode::PT_BIND: {
			if (p_is_nested) {
				codegen.generator->write_and_left_operand(p_previous_test);
			} else if (!p_is_first) {
				codegen.generator->write_or_left_operand(p_previous_test);
			}
			// Get the bind address.
			GDScriptCodeGenerator::Address bind = codegen.locals[p_pattern->bind->name];

			// Assign value to bound variable.
			codegen.generator->write_assign(bind, p_value_addr);
		}
			[[fallthrough]]; // Act like matching anything too.
		case GDScriptParser::PatternNode::PT_WILDCARD:
			// If this is a fall through we don't want to do this again.
			if (p_pattern->pattern_type != GDScriptParser::PatternNode::PT_BIND) {
				if (p_is_nested) {
					codegen.generator->write_and_left_operand(p_previous_test);
				} else if (!p_is_first) {
					codegen.generator->write_or_left_operand(p_previous_test);
				}
			}
			// This matches anything so just do the same as `if(true)`.
			// If this isn't the first, we need to OR with the previous pattern. If it's nested, we use AND instead.
			if (p_is_nested) {
				// Use the operator with the `true` constant so it works as always matching.
				GDScriptCodeGenerator::Address constant = codegen.add_constant(true);
				codegen.generator->write_and_right_operand(constant);
				codegen.generator->write_end_and(p_previous_test);
			} else if (!p_is_first) {
				// Use the operator with the `true` constant so it works as always matching.
				GDScriptCodeGenerator::Address constant = codegen.add_constant(true);
				codegen.generator->write_or_right_operand(constant);
				codegen.generator->write_end_or(p_previous_test);
			} else {
				// Just assign this value to the accumulator temporary.
				codegen.generator->write_assign_true(p_previous_test);
			}
			return p_previous_test;
	}

	_set_error("Compiler bug (please report): Reaching the end of pattern compilation without matching a pattern.", p_pattern);
	r_error = ERR_COMPILATION_FAILED;
	return p_previous_test;
}

List<GDScriptCodeGenerator::Address> GDScriptCompiler::_add_block_locals(CodeGen &codegen, const GDScriptParser::SuiteNode *p_block) {
	List<GDScriptCodeGenerator::Address> addresses;
	for (const GDScriptParser::SuiteNode::Local &local : p_block->locals) {
		if (local.type == GDScriptParser::SuiteNode::Local::PARAMETER || local.type == GDScriptParser::SuiteNode::Local::FOR_VARIABLE) {
			// Parameters are added directly from function and loop variables are declared explicitly.
			continue;
		}
		addresses.push_back(codegen.add_local(local.name, _gdtype_from_datatype(local.get_datatype(), codegen.script)));
	}
	return addresses;
}

// Avoid keeping in the stack long-lived references to objects, which may prevent `RefCounted` objects from being freed.
void GDScriptCompiler::_clear_block_locals(CodeGen &codegen, const List<GDScriptCodeGenerator::Address> &p_locals) {
	for (const GDScriptCodeGenerator::Address &local : p_locals) {
		if (local.type.can_contain_object()) {
			codegen.generator->clear_address(local);
		}
	}
}

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
namespace {
// A block-local escape proof. Do not speculate on aliases or recover the
// aggregate at runtime. Reject an unfamiliar use anywhere in the suffix.
struct ScalarAggregate {
	using Parser = GDScriptParser;
	using Node = Parser::Node;
	using Expr = Parser::ExpressionNode;
	using Id = Parser::IdentifierNode;
	const Parser::VariableNode *local = nullptr;
	bool require_scalar_inputs = false;
	LocalVector<const Expr *> values;
	LocalVector<StringName> keys;
	struct Access {
		const Parser::SubscriptNode *site;
		int index;
	};
	LocalVector<Access> accesses;

	// Only snapshot non-owning scalar values. In particular, keeping a
	// RefCounted alive until a different instruction would be observable.
	static bool is_scalar(const Expr *p_expr) {
		return scalar_type(p_expr->type_constraint);
	}

	static bool scalar_type(const Parser::DataType &type) {
		if (type.kind != Parser::DataType::BUILTIN || !type.is_hard_type() || type.is_meta_type || type.is_coroutine) {
			return false;
		}
		switch (type.builtin_type) {
			case Variant::BOOL:
			case Variant::INT:
			case Variant::FLOAT:
			case Variant::VECTOR2:
			case Variant::VECTOR2I:
			case Variant::VECTOR3I:
			case Variant::VECTOR3:
				return true;
			default:
				return false;
		}
	}

	static bool constant_key(const Expr *p_expr, StringName &r_key) {
		if (!p_expr->is_constant || (p_expr->reduced_value.get_type() != Variant::STRING && p_expr->reduced_value.get_type() != Variant::STRING_NAME)) {
			return false;
		}
		r_key = p_expr->reduced_value.operator StringName();
		return !r_key.is_empty() && String(r_key) == String(p_expr->reduced_value);
	}

	bool collect(const Expr *p_literal) {
		if (p_literal->is_constant || p_literal->type_constraint.has_container_element_types()) {
			return false;
		}
		if (p_literal->type == Node::ARRAY) {
			const auto *array = static_cast<const Parser::ArrayNode *>(p_literal);
			if (array->elements.size() > 8) {
				return false;
			}
			for (const Expr *element : array->elements) {
				values.push_back(element);
			}
		} else if (p_literal->type == Node::DICTIONARY) {
			const auto *dictionary = static_cast<const Parser::DictionaryNode *>(p_literal);
			if (dictionary->elements.size() > 8) {
				return false;
			}
			for (const auto &entry : dictionary->elements) {
				StringName key;
				if (dictionary->style == Parser::DictionaryNode::LUA_TABLE) {
					key = entry.key->reduced_value.operator StringName();
				} else if (!constant_key(entry.key, key)) {
					return false;
				}
				if (key.is_empty() || keys.has(key)) {
					return false;
				}
				keys.push_back(key);
				values.push_back(entry.value);
			}
		} else {
			return false;
		}
		for (const Expr *value : values) {
			if (!is_scalar(value) || !visit(value, true)) {
				return false;
			}
		}
		return !values.is_empty();
	}

	LocalVector<const Parser::VariableNode *> fields;

	Variant::Type field_type(int p_index) const {
		return fields.is_empty() ? values[p_index]->type_constraint.builtin_type : fields[p_index]->type_constraint.builtin_type;
	}

	bool access(const Parser::SubscriptNode *p_site, bool p_write = false) {
		if (p_site->base->type != Node::IDENTIFIER) {
			return false;
		}
		const auto *base = static_cast<const Id *>(p_site->base);
		if (!fields.is_empty() && (!p_site->is_attribute || base->name != local->identifier->name)) {
			return false;
		}
		if (base->name != local->identifier->name) {
			// Reading a different local through a constant key cannot expose
			// this aggregate. It may have its own independent escape proof.
			return !p_write && base->source == Id::LOCAL_VARIABLE && (p_site->is_attribute || p_site->index->is_constant);
		}
		if (base->source != Id::LOCAL_VARIABLE || base->variable_source != local) {
			return false;
		}
		return record_access(p_site);
	}

	bool record_access(const Parser::SubscriptNode *p_site) {
		int64_t index = -1;
		if (keys.is_empty()) {
			if (p_site->is_attribute || !p_site->index->is_constant || p_site->index->reduced_value.get_type() != Variant::INT) {
				return false;
			}
			index = p_site->index->reduced_value;
			if (index < 0) {
				index += int64_t(values.size());
			}
		} else {
			StringName key;
			if (p_site->is_attribute) {
				key = p_site->attribute->name;
			} else if (!constant_key(p_site->index, key)) {
				return false;
			}
			index = keys.find(key);
		}
		if (index < 0 || index >= int64_t(fields.is_empty() ? values.size() : fields.size())) {
			return false;
		}
		accesses.push_back(Access{ p_site, int(index) });
		return true;
	}

	bool visit(const Expr *p_expr, bool p_input = false, int p_depth = 0) {
		if (!p_expr || p_depth > 32) {
			return false;
		}
		// With an elided object no other code may observe the absence
		// of a live instance (e.g. through a getter or object monitor).
		if (!fields.is_empty()) {
			if (p_expr->is_constant) {
				return is_scalar(p_expr);
			}
			if (p_expr->type == Node::IDENTIFIER) {
				const auto *id = static_cast<const Id *>(p_expr);
				return id->name != local->identifier->name && is_scalar(id) &&
						(id->source == Id::LOCAL_VARIABLE || id->source == Id::LOCAL_ITERATOR || id->source == Id::FUNCTION_PARAMETER);
			}
			if (p_expr->type == Node::CALL) {
				return false;
			}
		}
		// Borrowing bypasses statement-end cleanup on a hit. A scalar
		// result alone does not rule out owning intermediate values.
		if (require_scalar_inputs && p_input && !is_scalar(p_expr)) {
			return false;
		}
		if (p_expr->is_constant) {
			return true;
		}
		switch (p_expr->type) {
			case Node::IDENTIFIER: {
				const auto *id = static_cast<const Id *>(p_expr);
				return id->name != local->identifier->name && (!p_input || id->source == Id::LOCAL_VARIABLE || id->source == Id::LOCAL_ITERATOR || id->source == Id::FUNCTION_PARAMETER);
			}
			case Node::UNARY_OPERATOR:
				return visit(static_cast<const Parser::UnaryOpNode *>(p_expr)->operand, p_input, p_depth + 1);
			case Node::BINARY_OPERATOR: {
				const auto *op = static_cast<const Parser::BinaryOpNode *>(p_expr);
				return visit(op->left_operand, p_input, p_depth + 1) && visit(op->right_operand, p_input, p_depth + 1);
			}
			case Node::CALL: {
				// A call can retain its arguments indefinitely. Prove it cannot
				// see this local as its receiver, callable or any argument.
				// Keep the call itself and its usual evaluation order intact.
				if (p_input) {
					return false;
				}
				const auto *call = static_cast<const Parser::CallNode *>(p_expr);
				const Expr *receiver = call->callee;
				if (!receiver || call->is_super) {
					return false;
				}
				if (receiver->type == Node::SUBSCRIPT) {
					const auto *method = static_cast<const Parser::SubscriptNode *>(receiver);
					if (!method->is_attribute) {
						return false;
					}
					receiver = method->base;
				}
				if (receiver->type != Node::SELF && (receiver->type != Node::IDENTIFIER ||
						static_cast<const Id *>(receiver)->name == local->identifier->name)) {
					return false;
				}
				for (const Expr *argument : call->arguments) {
					if (!visit(argument, false, p_depth + 1)) {
						return false;
					}
				}
				return true;
			}
			case Node::SUBSCRIPT:
				return !p_input && access(static_cast<const Parser::SubscriptNode *>(p_expr));
			default:
				return false;
		}
	}

	// The snapshot uses the initializer's typed temporary pool. Prove
	// that every store keeps this type, including a read from another
	// slot of the same literal. Unknown operands fail the whole proof.
	Variant::Type stored_type(const Expr *p_expr, int p_depth = 0) const {
		if (p_depth > 32) {
			return Variant::NIL;
		}
		if (p_expr->is_constant) {
			return p_expr->reduced_value.get_type();
		}
		if (p_expr->type == Node::CALL) {
			// Passing a scalar does not prove the type returned by the call.
			return Variant::NIL;
		}
		if (p_expr->type == Node::SUBSCRIPT) {
			for (const Access &item : accesses) {
				if (item.site == p_expr) {
					return field_type(item.index);
				}
			}
			return Variant::NIL;
		}
		if (p_expr->type == Node::BINARY_OPERATOR) {
			const auto *op = static_cast<const Parser::BinaryOpNode *>(p_expr);
			if (op->variant_op != Variant::OP_ADD && op->variant_op != Variant::OP_SUBTRACT && op->variant_op != Variant::OP_MULTIPLY &&
					op->variant_op != Variant::OP_BIT_AND && op->variant_op != Variant::OP_BIT_OR && op->variant_op != Variant::OP_BIT_XOR) {
				return Variant::NIL;
			}
			const Variant::Type left = stored_type(op->left_operand, p_depth + 1);
			const Variant::Type right = stored_type(op->right_operand, p_depth + 1);
			if (left == Variant::NIL || right == Variant::NIL) {
				return Variant::NIL;
			}
			return Variant::get_operator_return_type(op->variant_op, left, right);
		}
		return is_scalar(p_expr) ? p_expr->type_constraint.builtin_type : Variant::NIL;
	}

	bool store(const Parser::AssignmentNode *p_assignment) {
		if (p_assignment->use_conversion_assign || !visit(p_assignment->assigned_value) ||
				!access(static_cast<const Parser::SubscriptNode *>(p_assignment->assignee), true)) {
			return false;
		}
		const Variant::Type target = field_type(accesses[accesses.size() - 1].index);
		const Variant::Type source = stored_type(p_assignment->assigned_value);
		if (source == Variant::NIL) {
			return false;
		}
		if (p_assignment->operation == Parser::AssignmentNode::OP_NONE) {
			return source == target;
		}
		const Variant::Operator op = p_assignment->variant_op;
		return (op == Variant::OP_ADD || op == Variant::OP_SUBTRACT || op == Variant::OP_MULTIPLY) &&
				Variant::get_operator_return_type(op, target, source) == target;
	}

	// Keep snapshots on paths that only use fields. On an escaping path
	// restore the original value once, immediately before its first unknown
	// use. That path then uses ordinary operations, including aliasing.
	LocalVector<const Node *> materialize;
	bool allow_partial = false;
	// Only sites that may reach the next statement invalidate snapshots
	// after a join. Keep all sites, including terminal ones, for emission.
	uint32_t joining_sites = 0;

	bool scan_statement(const Node *statement, int p_depth, int &r_budget) {
		const Expr *value = nullptr;
		switch (statement->type) {
			case Node::IF: {
				const auto *branch = static_cast<const Parser::IfNode *>(statement);
				if (!visit(branch->condition) || !scan(branch->true_block, 0, p_depth + 1, r_budget) ||
						(branch->false_block && !scan(branch->false_block, 0, p_depth + 1, r_budget))) {
					return false;
				}
				return true;
			}
			case Node::BREAK:
			case Node::CONTINUE:
				return allow_partial; // No container reference to materialize.
			case Node::PASS:
				return true;
			case Node::VARIABLE: {
				if (!fields.is_empty()) {
					return false;
				}
				value = static_cast<const Parser::VariableNode *>(statement)->initializer;
				if (value && (value->type == Node::ARRAY || value->type == Node::DICTIONARY)) {
					// A second literal must be entirely independent of this one.
					ScalarAggregate other;
					other.local = local;
					if (!other.collect(value)) {
						return false;
					}
					return true;
				}
			} break;
			case Node::ASSIGNMENT: {
				const auto *assign = static_cast<const Parser::AssignmentNode *>(statement);
				if (assign->assignee->type == Node::SUBSCRIPT) {
					if (!store(assign)) {
						return false;
					}
					return true;
				}
				if (assign->assignee->type != Node::IDENTIFIER || !visit(assign->assignee)) {
					return false;
				}
				value = assign->assigned_value;
			} break;
			case Node::CALL:
				value = static_cast<const Parser::CallNode *>(statement);
				break;
			case Node::RETURN:
				value = static_cast<const Parser::ReturnNode *>(statement)->return_value;
				if (!value && allow_partial) {
					return true;
				}
				break;
			default:
				return false;
		}
		return visit(value);
	}

	bool scan(const Parser::SuiteNode *p_block, int p_next, int p_depth, int &r_budget) {
		const int count = int(p_block->statements.size()) - p_next;
		if (p_depth > 4 || count > 12 || count > r_budget) {
			return false;
		}
		r_budget -= count;
		bool joined = false;
		for (int i = p_next; i < int(p_block->statements.size()); i++) {
			const Node *statement = p_block->statements[i];
			const uint32_t old_reads = accesses.size();
			const uint32_t old_sites = materialize.size();
			const uint32_t old_joining = joining_sites;
			if (!scan_statement(statement, p_depth, r_budget)) {
				if (!allow_partial || p_depth == 0 || joined) {
					return false;
				}
				// Roll back any partial traversal of this statement. No
				// substitution is legal in the remainder of this branch.
				accesses.resize(old_reads);
				materialize.resize(old_sites);
				materialize.push_back(statement);
				joining_sites = old_joining;
				// Only IF suites are traversed recursively. An unconditional
				// exit here leaves the declaring suite or its current iteration.
				if (statement->type != Node::RETURN) {
					if (i + 1 < int(p_block->statements.size())) {
						const auto next = p_block->statements[i + 1]->type;
						if (next == Node::RETURN || next == Node::BREAK || next == Node::CONTINUE) {
							return true;
						}
					}
					joining_sites++;
				}
				return true;
			}
			// An alias may have mutated the real container on just one
			// incoming edge. Only unrelated work is legal after this join.
			if (joined && (old_reads != accesses.size() || old_sites != materialize.size())) {
				return false;
			}
			joined = joined || old_joining != joining_sites;
		}
		return true;
	}

	// A short postorder program, local to this call. Keep the callee's
	// grouping and operator types, including intermediate rounding.
	struct Projection {
		enum Kind { FIELD, PARAMETER, CONSTANT, LOCAL, BINARY } kind;
		Variant::Type type;
		int left = -1;
		int right = -1;
		Variant::Operator op = Variant::OP_MAX;
		const Expr *constant = nullptr;
	};
	LocalVector<Projection> projection;

	static bool numeric(Variant::Type p_type) {
		return p_type == Variant::INT || p_type == Variant::FLOAT || p_type == Variant::VECTOR2 || p_type == Variant::VECTOR3;
	}

	int project(const Expr *p_expr, const Parser::FunctionNode *p_fn, const LocalVector<int> &p_initializers, int &r_budget) {
		if (!p_expr || --r_budget < 0) {
			return -1;
		}

		if (p_expr->is_constant && numeric(p_expr->reduced_value.get_type())) {
			// The caller and callee have distinct constant pools. Interning
			// across them can collapse signed zeros or different NaN payloads,
			// including individual vector components. Keep such values local.
			const Variant &literal = p_expr->reduced_value;
			if (literal.get_type() != Variant::INT) {
				if (literal.get_type() != Variant::FLOAT || double(literal) == 0.0 || Math::is_nan(double(literal))) {
					return -1;
				}
			}
			projection.push_back({ Projection::CONSTANT, literal.get_type(), -1, -1, Variant::OP_MAX, p_expr });
		} else if (p_expr->type == Node::SUBSCRIPT) {
			const auto *site = static_cast<const Parser::SubscriptNode *>(p_expr);
			if (site->base->type != Node::IDENTIFIER) {
				return -1;
			}
			const auto *base = static_cast<const Id *>(site->base);
			if (base->source != Id::FUNCTION_PARAMETER || base->parameter_source != p_fn->parameters[0] || !record_access(site)) {
				return -1;
			}
			const int index = accesses[accesses.size() - 1].index;
			const Variant::Type type = values[index]->type_constraint.builtin_type;
			if (!numeric(type)) {
				return -1;
			}
			projection.push_back({ Projection::FIELD, type, index });
		} else if (p_expr->type == Node::IDENTIFIER) {
			const auto *id = static_cast<const Id *>(p_expr);
			if (id->source == Id::LOCAL_VARIABLE) {
				// Resolve by declaration identity. Earlier initializers stay live
				// until the entire program has consumed their results.
				for (uint32_t i = 0; i < p_initializers.size(); i++) {
					if (p_fn->body->statements[i] == id->variable_source) {
						const int index = p_initializers[i];
						projection.push_back({ Projection::LOCAL, projection[index].type, index });
						return int(projection.size()) - 1;
					}
				}
				return -1;
			}
			if (id->source != Id::FUNCTION_PARAMETER) {
				return -1;
			}
			// The container itself is never a legal value in this expression.
			const int index = p_fn->parameters.find(id->parameter_source);
			if (index <= 0) {
				return -1;
			}
			projection.push_back({ Projection::PARAMETER, p_fn->parameters[index]->type_constraint.builtin_type, index });
		} else if (p_expr->type == Node::BINARY_OPERATOR) {
			const auto *op = static_cast<const Parser::BinaryOpNode *>(p_expr);
			if (op->variant_op != Variant::OP_ADD && op->variant_op != Variant::OP_SUBTRACT && op->variant_op != Variant::OP_MULTIPLY) {
				return -1;
			}
			const int lhs = project(op->left_operand, p_fn, p_initializers, r_budget);
			if (lhs < 0) {
				return -1;
			}
			const int rhs = project(op->right_operand, p_fn, p_initializers, r_budget);
			if (rhs < 0) {
				return -1;
			}
			const Variant::Type type = Variant::get_operator_return_type(op->variant_op, projection[lhs].type, projection[rhs].type);
			if (!numeric(type)) {
				return -1;
			}
			projection.push_back({ Projection::BINARY, type, lhs, rhs, op->variant_op });
		} else {
			return -1;
		}
		return int(projection.size()) - 1;
	}

	// The aggregate has one use and every read in the resolved helper is
	// accounted for. Do not inline a publisher, callback or coroutine.
	const Parser::CallNode *borrow(const Parser::ClassNode *p_class, const Node *p_next, const StringName &p_native) {
		const Expr *rhs = nullptr;
		if (p_next->type == Node::RETURN) {
			rhs = static_cast<const Parser::ReturnNode *>(p_next)->return_value;
		} else if (p_next->type == Node::ASSIGNMENT) {
			const auto *assign = static_cast<const Parser::AssignmentNode *>(p_next);
			const Expr *dst = assign->assignee;
			if (dst->type != Node::IDENTIFIER || static_cast<const Id *>(dst)->source != Id::LOCAL_VARIABLE ||
					!is_scalar(dst) || !numeric(dst->type_constraint.builtin_type)) {
				return nullptr;
			}
			rhs = assign->assigned_value;
		}
		if (!rhs || rhs->type != Node::CALL || !is_scalar(rhs) || !numeric(rhs->type_constraint.builtin_type)) {
			return nullptr;
		}
		const auto *call = static_cast<const Parser::CallNode *>(rhs);
		const StringName &name = call->function_name;
		if (call->is_super || call->is_static || call->get_callee_type() != Node::IDENTIFIER ||
				call->arguments.is_empty() || call->arguments.size() > 4 || call->arguments[0]->type != Node::IDENTIFIER ||
				name == SNAME("new") || name == SNAME("_ready") || name == SNAME("free") ||
				!p_class->has_function(name) || Parser::get_builtin_type(name) < Variant::VARIANT_MAX ||
				Variant::has_utility_function(name) || GDScriptUtilityFunctions::function_exists(name) || ClassDB::has_method(p_native, name)) {
			return nullptr;
		}
		const auto *arg = static_cast<const Id *>(call->arguments[0]);
		const auto *fn = p_class->get_member(name).function;
		if (arg->source != Id::LOCAL_VARIABLE || arg->variable_source != local || fn->is_static || fn->is_abstract ||
				fn->is_coroutine || fn->is_vararg() || fn->parameters.size() != call->arguments.size() || !fn->default_arg_values.is_empty() ||
				!fn->body || fn->body->statements.is_empty() || fn->body->statements.size() > 4 ||
				fn->body->statements[fn->body->statements.size() - 1]->type != Node::RETURN) {
			return nullptr;
		}
		const auto &param = fn->parameters[0]->type_constraint;
		const auto &ret = fn->return_type_constraint;
		if (param.kind != Parser::DataType::BUILTIN || !param.is_hard_type() || param.has_container_element_types() ||
				param.builtin_type != (keys.is_empty() ? Variant::ARRAY : Variant::DICTIONARY) ||
				ret.kind != Parser::DataType::BUILTIN || !ret.is_hard_type() || ret.builtin_type != rhs->type_constraint.builtin_type) {
			return nullptr;
		}
		for (uint32_t i = 1; i < call->arguments.size(); i++) {
			// Only direct scalar reads. Evaluating a call, getter or conversion
			// before the fallback constructs its argument could change behavior.
			const Expr *extra = call->arguments[i];
			const auto &formal = fn->parameters[i]->type_constraint;
			if ((!extra->is_constant && extra->type != Node::IDENTIFIER) || !visit(extra, true) ||
					formal.kind != Parser::DataType::BUILTIN || !formal.is_hard_type() || !numeric(formal.builtin_type) ||
					formal.builtin_type != extra->type_constraint.builtin_type) {
				return nullptr;
			}
		}
		// Accept a straight-line prefix of numeric local declarations only.
		// Charge every initializer to the same expression budget as the return.
		int budget = 15;
		LocalVector<int> initializers;
		const auto &body = fn->body->statements;
		const int last = int(body.size()) - 1;
		for (int i = 0; i < last; i++) {
			if (body[i]->type != Node::VARIABLE) {
				return nullptr;
			}
			const auto *decl = static_cast<const Parser::VariableNode *>(body[i]);
			const auto &type = decl->type_constraint;
			if (!scalar_type(type) || !numeric(type.builtin_type)) {
				return nullptr;
			}
			const int slot = project(decl->initializer, fn, initializers, budget);
			// A dynamic subscript may normally need a conversion check. Elide
			// that check only when the projected value already has the exact type.
			if (slot < 0 || projection[slot].type != type.builtin_type) {
				return nullptr;
			}
			initializers.push_back(slot);
		}
		const Expr *value = static_cast<const Parser::ReturnNode *>(body[last])->return_value;
		const int root = project(value, fn, initializers, budget);
		if (root < 0 || accesses.is_empty() || projection[root].type != ret.builtin_type) {
			return nullptr;
		}
		return call;
	}

	// A previous iteration's instance can stay alive across the back edge,
	// and recycled temporaries may retain a reference beyond the block.
	// Restrict the rest of the function to code that cannot run user code,
	// reload the class, inspect the live object count or release an owner.
	static bool plain_value(const Expr *p_expr, int p_depth = 0) {
		if (!p_expr || p_depth > 16 || !is_scalar(p_expr)) {
			return false;
		}
		if (p_expr->is_constant) {
			return true;
		}
		switch (p_expr->type) {
			case Node::IDENTIFIER: {
				const auto *id = static_cast<const Id *>(p_expr);
				return id->source == Id::LOCAL_VARIABLE || id->source == Id::LOCAL_ITERATOR || id->source == Id::FUNCTION_PARAMETER;
			}
			case Node::UNARY_OPERATOR:
				return plain_value(static_cast<const Parser::UnaryOpNode *>(p_expr)->operand, p_depth + 1);
			case Node::BINARY_OPERATOR: {
				const auto *op = static_cast<const Parser::BinaryOpNode *>(p_expr);
				return plain_value(op->left_operand, p_depth + 1) && plain_value(op->right_operand, p_depth + 1);
			}
			case Node::SUBSCRIPT: {
				const auto *site = static_cast<const Parser::SubscriptNode *>(p_expr);
				return site->is_attribute && plain_value(site->base, p_depth + 1);
			}
			case Node::CALL: {
				const auto *call = static_cast<const Parser::CallNode *>(p_expr);
				if (call->is_super || call->get_callee_type() != Node::IDENTIFIER || Parser::get_builtin_type(call->function_name) >= Variant::VARIANT_MAX) {
					return false;
				}
				for (const Expr *arg : call->arguments) {
					if (!plain_value(arg, p_depth + 1)) {
						return false;
					}
				}
				return true;
			}
			default:
				return false;
		}
	}

	static bool plain_context(const Parser::FunctionNode *p_function, const Parser::SuiteNode *p_block, int p_index) {
		if (p_function->is_coroutine || p_function->is_vararg() || p_function->source_lambda) {
			return false;
		}
		for (const auto *arg : p_function->parameters) {
			if (arg->initializer || !scalar_type(arg->type_constraint)) {
				return false;
			}
		}
		// Only a chain of integer loops may enclose the allocation. The
		// allocation's own suffix is checked separately by scan().
		const Parser::SuiteNode *block = p_function->body;
		for (int depth = 0; block && depth <= 4; depth++) {
			const Parser::SuiteNode *next = nullptr;
			const int end = block == p_block ? p_index : int(block->statements.size());
			if (end > 12) {
				return false;
			}
			for (int i = 0; i < end; i++) {
				const Node *node = block->statements[i];
				if (node->type == Node::VARIABLE) {
					const auto *var = static_cast<const Parser::VariableNode *>(node);
					if (!scalar_type(var->type_constraint) || !plain_value(var->initializer)) {
						return false;
					}
				} else if (node->type == Node::FOR && !next && block != p_block) {
					const auto *loop = static_cast<const Parser::ForNode *>(node);
					if (!plain_value(loop->list) || loop->list->type_constraint.builtin_type != Variant::INT || loop->use_conversion_assign) {
						return false;
					}
					next = loop->loop;
				} else if (node->type != Node::RETURN || !plain_value(static_cast<const Parser::ReturnNode *>(node)->return_value)) {
					return false;
				}
			}
			if (block == p_block) {
				return true;
			}
			block = next;
		}
		return false;
	}

	// Only a directly declared, concrete class of plain value fields.
	// Unknown code, conversions, aliases or any object-valued use reject
	// the entire candidate. No object is ever reconstructed in this mode.
	const Parser::ClassNode *analyze_object(const Parser::VariableNode *p_local, const Parser::ClassNode *p_owner,
			const Parser::SuiteNode *p_block, int p_next) {
		local = p_local;
		const auto *call = static_cast<const Parser::CallNode *>(p_local->initializer);
		if (call->is_super || !call->arguments.is_empty() || call->function_name != SNAME("new") ||
				!call->callee || call->callee->type != Node::SUBSCRIPT) {
			return nullptr;
		}
		const auto *site = static_cast<const Parser::SubscriptNode *>(call->callee);
		if (!site->is_attribute || site->base->type != Node::IDENTIFIER) {
			return nullptr;
		}
		const auto *id = static_cast<const Id *>(site->base);
		if (id->source != Id::MEMBER_CLASS || !p_owner->has_member(id->name)) {
			return nullptr;
		}
		const auto member = p_owner->get_member(id->name);
		if (member.type != Parser::ClassNode::Member::CLASS) {
			return nullptr;
		}
		const Parser::ClassNode *cls = member.m_class;
		if (cls->outer != p_owner || cls->is_abstract || cls->base_type.kind != Parser::DataType::NATIVE ||
				cls->base_type.native_type != SNAME("RefCounted") || cls->members.is_empty() || cls->members.size() > 8) {
			return nullptr;
		}
		for (const auto &m : cls->members) {
			if (m.type != Parser::ClassNode::Member::VARIABLE) {
				return nullptr;
			}
			const Parser::VariableNode *field = m.variable;
			const auto &type = field->type_constraint;
			if (field->is_static || field->onready || field->exported || field->property != Parser::VariableNode::PROP_NONE ||
					field->use_conversion_assign || !scalar_type(type)) {
				return nullptr;
			}
			if (field->initializer) {
				const Variant &value = field->initializer->reduced_value;
				// Do not merge signed zeros or NaNs across constant pools.
				if (!field->initializer->is_constant || value.get_type() != type.builtin_type ||
						(type.builtin_type != Variant::INT && type.builtin_type != Variant::BOOL &&
								(type.builtin_type != Variant::FLOAT || double(value) == 0.0 || Math::is_nan(double(value))))) {
					return nullptr;
				}
			}
			fields.push_back(field);
			keys.push_back(field->identifier->name);
		}
		int budget = 24;
		return scan(p_block, p_next, 0, budget) && !accesses.is_empty() ? cls : nullptr;
	}

	bool analyze(const Parser::VariableNode *p_local, const Parser::SuiteNode *p_block, int p_next) {
		local = p_local;
		int budget = 32;
		allow_partial = true;
		return !p_local->use_conversion_assign && collect(p_local->initializer) &&
				scan(p_block, p_next, 0, budget) && !accesses.is_empty();
	}
};
} // namespace
#endif

Error GDScriptCompiler::_parse_block(CodeGen &codegen, const GDScriptParser::SuiteNode *p_block, bool p_add_locals, bool p_clear_locals) {
	Error err = OK;
	GDScriptCodeGenerator *gen = codegen.generator;
#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
	int scalar_slots = 0;
#endif
	List<GDScriptCodeGenerator::Address> block_locals;

	gen->clear_temporaries();
	codegen.start_block();

	if (p_add_locals) {
		block_locals = _add_block_locals(codegen, p_block);
	}

	for (int i = 0; i < int(p_block->statements.size()); i++) {
		const GDScriptParser::Node *s = p_block->statements[i];
		gen->write_newline(s->start_line);

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
		if (const auto *pending = codegen.materializations.getptr(s)) {
			for (const auto &item : *pending) {
				if (item.dictionary) {
					gen->write_construct_dictionary(item.local, item.inputs);
				} else {
					gen->write_construct_array(item.local, item.inputs);
				}
			}
		}
#endif
		switch (s->type) {
			case GDScriptParser::Node::MATCH: {
				const GDScriptParser::MatchNode *match = static_cast<const GDScriptParser::MatchNode *>(s);

				codegen.start_block(); // Add an extra block, since @special locals belong to the match scope.

				// Evaluate the match expression.
				GDScriptCodeGenerator::Address value = codegen.add_local("@match_value", _gdtype_from_datatype(match->test->type_constraint, codegen.script));
				GDScriptCodeGenerator::Address value_expr = _parse_expression(codegen, err, match->test);
				if (err) {
					return err;
				}

				// Assign to local.
				// TODO: This can be improved by passing the target to parse_expression().
				gen->write_assign(value, value_expr);

				if (value_expr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}

				// Then, let's save the type of the value in the stack too, so we can reuse for later comparisons.
				GDScriptDataType typeof_type;
				typeof_type.kind = GDScriptDataType::BUILTIN;
				typeof_type.builtin_type = Variant::INT;
				GDScriptCodeGenerator::Address type = codegen.add_local("@match_type", typeof_type);

				Vector<GDScriptCodeGenerator::Address> typeof_args;
				typeof_args.push_back(value);
				gen->write_call_utility(type, "typeof", typeof_args);

				// Now we can actually start testing.
				// For each branch.
				for (uint32_t j = 0; j < match->branches.size(); j++) {
					if (j > 0) {
						// Use `else` to not check the next branch after matching.
						gen->write_else();
					}

					const GDScriptParser::MatchBranchNode *branch = match->branches[j];

					codegen.start_block(); // Add an extra block, since binds belong to the match branch scope.

					// Add locals in block before patterns, so temporaries don't use the stack address for binds.
					List<GDScriptCodeGenerator::Address> branch_locals = _add_block_locals(codegen, branch->block);

					gen->write_newline(branch->start_line);

					// For each pattern in branch.
					GDScriptCodeGenerator::Address pattern_result = codegen.add_temporary();
					for (uint32_t k = 0; k < branch->patterns.size(); k++) {
						pattern_result = _parse_match_pattern(codegen, err, branch->patterns[k], value, type, pattern_result, k == 0, false);
						if (err != OK) {
							return err;
						}
					}

					// If there's a guard, check its condition too.
					if (branch->guard_body != nullptr) {
						// Do this first so the guard does not run unless the pattern matched.
						gen->write_and_left_operand(pattern_result);

						// Don't actually use the block for the guard.
						// The binds are already in the locals and we don't want to clear the result of the guard condition before we check the actual match.
						GDScriptCodeGenerator::Address guard_result = _parse_expression(codegen, err, static_cast<GDScriptParser::ExpressionNode *>(branch->guard_body->statements[0]));
						if (err) {
							return err;
						}

						gen->write_and_right_operand(guard_result);
						gen->write_end_and(pattern_result);

						if (guard_result.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
							codegen.generator->pop_temporary();
						}
					}

					// Check if pattern did match.
					gen->write_if(pattern_result);

					// Remove the result from stack.
					gen->pop_temporary();

					// Parse the branch block.
					err = _parse_block(codegen, branch->block, false); // Don't add locals again.
					if (err) {
						return err;
					}

					_clear_block_locals(codegen, branch_locals);

					codegen.end_block(); // Get out of extra block for binds.
				}

				// End all nested `if`s.
				for (uint32_t j = 0; j < match->branches.size(); j++) {
					gen->write_endif();
				}

				codegen.end_block(); // Get out of extra block for match's @special locals.
			} break;
			case GDScriptParser::Node::IF: {
				const GDScriptParser::IfNode *if_n = static_cast<const GDScriptParser::IfNode *>(s);
				GDScriptCodeGenerator::Address condition = _parse_expression(codegen, err, if_n->condition);
				if (err) {
					return err;
				}

				gen->write_if(condition);

				if (condition.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}

				err = _parse_block(codegen, if_n->true_block);
				if (err) {
					return err;
				}

				if (if_n->false_block) {
					gen->write_else();

					err = _parse_block(codegen, if_n->false_block);
					if (err) {
						return err;
					}
				}

				gen->write_endif();
			} break;
			case GDScriptParser::Node::FOR: {
				const GDScriptParser::ForNode *for_n = static_cast<const GDScriptParser::ForNode *>(s);

				if (_try_unboxed_loop(codegen, err, for_n)) {
					if (err) {
						return err;
					}
					break;
				}

				// Add an extra block, since the iterator and @special locals belong to the loop scope.
				// Also we use custom logic to clear block locals.
				codegen.start_block();

				GDScriptCodeGenerator::Address iterator = codegen.add_local(for_n->variable->name, _gdtype_from_datatype(for_n->variable->type_constraint, codegen.script));

				// Optimize `range()` call to not allocate an array.
				GDScriptParser::CallNode *range_call = nullptr;
				if (for_n->list && for_n->list->type == GDScriptParser::Node::CALL) {
					GDScriptParser::CallNode *call = static_cast<GDScriptParser::CallNode *>(for_n->list);
					if (call->get_callee_type() == GDScriptParser::Node::IDENTIFIER) {
						if (static_cast<GDScriptParser::IdentifierNode *>(call->callee)->name == "range") {
							range_call = call;
						}
					}
				}

				int array_exit = -1;
				gen->start_for(iterator.type, _gdtype_from_datatype(for_n->list->type_constraint, codegen.script), range_call != nullptr);

				if (range_call != nullptr) {
					Vector<GDScriptCodeGenerator::Address> args;
					args.resize(range_call->arguments.size());

					for (int j = 0; j < args.size(); j++) {
						args.write[j] = _parse_expression(codegen, err, range_call->arguments[j]);
						if (err) {
							return err;
						}
					}

					switch (args.size()) {
						case 1:
							gen->write_for_range_assignment(codegen.add_constant(0), args[0], codegen.add_constant(1));
							array_exit = _try_array_loop(codegen, for_n, true);
							break;
						case 2:
							gen->write_for_range_assignment(args[0], args[1], codegen.add_constant(1));
							break;
						case 3:
							gen->write_for_range_assignment(args[0], args[1], args[2]);
							break;
						default:
							_set_error(R"*(Analyzer bug: Wrong "range()" argument count.)*", range_call);
							return ERR_BUG;
					}

					for (int j = 0; j < args.size(); j++) {
						if (args[j].mode == GDScriptCodeGenerator::Address::TEMPORARY) {
							codegen.generator->pop_temporary();
						}
					}
				} else {
					GDScriptCodeGenerator::Address list = _parse_expression(codegen, err, for_n->list);
					if (err) {
						return err;
					}

					gen->write_for_list_assignment(list);
					array_exit = _try_array_loop(codegen, for_n, false);

					if (list.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						codegen.generator->pop_temporary();
					}
				}

				gen->write_for(iterator, for_n->use_conversion_assign, range_call != nullptr);

				// Loop variables must be cleared even when `break`/`continue` is used.
				List<GDScriptCodeGenerator::Address> loop_locals = _add_block_locals(codegen, for_n->loop);

				//_clear_block_locals(codegen, loop_locals); // Inside loop, before block - for `continue`. // TODO

				err = _parse_block(codegen, for_n->loop, false); // Don't add locals again.
				if (err) {
					return err;
				}

				gen->write_endfor(range_call != nullptr);
				if (array_exit >= 0) {
					gen->end_array_loop(array_exit);
				}

				_clear_block_locals(codegen, loop_locals); // Outside loop, after block - for `break` and normal exit.

				codegen.end_block(); // Get out of extra block for loop iterator, @special locals, and custom locals clearing.
			} break;
			case GDScriptParser::Node::WHILE: {
				const GDScriptParser::WhileNode *while_n = static_cast<const GDScriptParser::WhileNode *>(s);

				codegen.start_block(); // Add an extra block, since we use custom logic to clear block locals.

				gen->start_while_condition();

				GDScriptCodeGenerator::Address condition = _parse_expression(codegen, err, while_n->condition);
				if (err) {
					return err;
				}

				gen->write_while(condition);

				if (condition.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}

				// Loop variables must be cleared even when `break`/`continue` is used.
				List<GDScriptCodeGenerator::Address> loop_locals = _add_block_locals(codegen, while_n->loop);

				//_clear_block_locals(codegen, loop_locals); // Inside loop, before block - for `continue`. // TODO

				err = _parse_block(codegen, while_n->loop, false); // Don't add locals again.
				if (err) {
					return err;
				}

				gen->write_endwhile();

				_clear_block_locals(codegen, loop_locals); // Outside loop, after block - for `break` and normal exit.

				codegen.end_block(); // Get out of extra block for custom locals clearing.
			} break;
			case GDScriptParser::Node::BREAK: {
				gen->write_break();
			} break;
			case GDScriptParser::Node::CONTINUE: {
				gen->write_continue();
			} break;
			case GDScriptParser::Node::RETURN: {
				const GDScriptParser::ReturnNode *return_n = static_cast<const GDScriptParser::ReturnNode *>(s);

				GDScriptCodeGenerator::Address return_value;

				if (return_n->return_value != nullptr) {
					return_value = _parse_expression(codegen, err, return_n->return_value);
					if (err) {
						return err;
					}
				}

				if (return_n->void_return) {
					// Always return `null`, even if the expression is a call to a `void` function.
					gen->write_return(codegen.add_constant(Variant()), false);
				} else {
					gen->write_return(return_value, return_n->use_conversion);
				}
				if (return_value.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
			} break;
			case GDScriptParser::Node::ASSERT: {
#ifdef DEBUG_ENABLED
				const GDScriptParser::AssertNode *as = static_cast<const GDScriptParser::AssertNode *>(s);

				GDScriptCodeGenerator::Address condition = _parse_expression(codegen, err, as->condition);
				if (err) {
					return err;
				}

				GDScriptCodeGenerator::Address message;

				if (as->message) {
					message = _parse_expression(codegen, err, as->message);
					if (err) {
						return err;
					}
				}
				gen->write_assert(condition, message);

				if (condition.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
				if (message.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
#endif
			} break;
			case GDScriptParser::Node::BREAKPOINT: {
#ifdef DEBUG_ENABLED
				gen->write_breakpoint();
#endif
			} break;
			case GDScriptParser::Node::VARIABLE: {
				const GDScriptParser::VariableNode *lv = static_cast<const GDScriptParser::VariableNode *>(s);
				// Should be already in stack when the block began.
				GDScriptCodeGenerator::Address local = codegen.locals[lv->identifier->name];
				GDScriptDataType local_type = _gdtype_from_datatype(lv->type_constraint, codegen.script);

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
				if (lv->initializer && lv->initializer->type == GDScriptParser::Node::CALL && !lv->use_conversion_assign &&
						codegen.class_node && codegen.function_node && !codegen.is_static && !codegen.function_node->is_static &&
						!GDScriptLanguage::get_singleton()->should_track_locals() && !GDScriptLanguage::get_singleton()->should_track_call_stack() &&
						bool(GLOBAL_GET("gdscript/experimental/replace_local_ref_counted"))) {
					ScalarAggregate object;
					const auto *cls = object.analyze_object(lv, codegen.class_node, p_block, i + 1);
					const Ref<GDScript> *child = cls ? codegen.script->subclasses.getptr(cls->identifier->name) : nullptr;
					if (child && child->is_valid() && (local_type.kind == GDScriptDataType::VARIANT || local_type.script_type == child->ptr()) &&
							ScalarAggregate::plain_context(codegen.function_node, p_block, i)) {
						// The suffix contains only POD operations and no declarations.
						// Compile both paths, since reload can change the constructor,
						// properties or layout without changing the class identity.
						GDScriptParser::SuiteNode tail;
						tail.is_in_loop = p_block->is_in_loop;
						for (int j = i + 1; j < int(p_block->statements.size()); j++) {
							tail.statements.push_back(p_block->statements[j]);
						}
						gen->write_if_borrowable(codegen.add_constant(*child), local);
						LocalVector<GDScriptCodeGenerator::Address> slots;
						for (const auto *field : object.fields) {
							const auto slot = codegen.add_temporary(_gdtype_from_datatype(field->type_constraint, codegen.script));
							if (field->initializer) {
								gen->write_assign(slot, codegen.add_constant(field->initializer->reduced_value));
							} else {
								gen->clear_address(slot);
							}
							slots.push_back(slot);
						}
						for (const auto &item : object.accesses) {
							codegen.scalar_accesses.insert(item.site, slots[item.index]);
						}
						// Dynamic expressions also allocate Variant temporaries.
						// Keep this extra copy of the suffix off the reference
						// FIFO: its order affects later getter destruction even
						// if execution never reaches this branch.
						gen->swap_scalar_temporaries();
						err = _parse_block(codegen, &tail, false, false);
						gen->swap_scalar_temporaries();
						if (err) {
							return err;
						}
						for (const auto &item : object.accesses) {
							codegen.scalar_accesses.erase(item.site);
						}
						for (uint32_t j = 0; j < slots.size(); j++) {
							gen->pop_temporary();
						}

						gen->write_else();
						const auto result = _parse_expression(codegen, err, lv->initializer);
						if (err) {
							return err;
						}
						gen->write_assign(local, result);
						gen->pop_temporary();
						gen->clear_temporaries();
						err = _parse_block(codegen, &tail, false, false);
						if (err) {
							return err;
						}
						gen->write_endif();
						i = int(p_block->statements.size()) - 1;
						break;
					}
				}
				if (lv->initializer && (lv->initializer->type == GDScriptParser::Node::ARRAY || lv->initializer->type == GDScriptParser::Node::DICTIONARY) &&
						(local_type.kind == GDScriptDataType::VARIANT || (local_type.kind == GDScriptDataType::BUILTIN &&
								local_type.builtin_type == (lv->initializer->type == GDScriptParser::Node::ARRAY ? Variant::ARRAY : Variant::DICTIONARY))) &&
						!local_type.has_container_element_types()) {
					GDScriptLanguage *language = GDScriptLanguage::get_singleton();
					ScalarAggregate aggregate;
					if (!language->should_track_call_stack() && !language->should_track_locals() && aggregate.analyze(lv, p_block, i + 1)) {
						// Pin snapshots below expression temporaries for the remainder of
						// the suite. Never substitute a mutable source address at a read.
						using Address = GDScriptCodeGenerator::Address;
						LocalVector<Address> snapshots;
						LocalVector<Address> sources;
						for (const auto *element : aggregate.values) {
							snapshots.push_back(codegen.add_temporary(_gdtype_from_datatype(element->type_constraint, codegen.script)));
							scalar_slots++;
						}
						// Keep the original container result slot in the reference
						// pool's FIFO order. Skipping it can reorder destructors of
						// unrelated getter results on a later return.
						const Address container = codegen.add_temporary();
						for (const auto *element : aggregate.values) {
							sources.push_back(_parse_expression(codegen, err, element));
							if (err) {
								return err;
							}
						}
						for (uint32_t j = 0; j < sources.size(); j++) {
							gen->write_assign(snapshots[j], sources[j]);
						}
						gen->write_assign_null(container);
						gen->write_assign_null(local);
						if (!aggregate.materialize.is_empty()) {
							CodeGen::Materialization plan;
							plan.local = local;
							plan.dictionary = !aggregate.keys.is_empty();
							for (uint32_t j = 0; j < snapshots.size(); j++) {
								if (plan.dictionary) {
									const auto *dict = static_cast<const GDScriptParser::DictionaryNode *>(lv->initializer);
									plan.inputs.push_back(dict->style == GDScriptParser::DictionaryNode::LUA_TABLE
													? codegen.add_constant(aggregate.keys[j])
													: codegen.add_constant(dict->elements[j].key->reduced_value));
								}
								plan.inputs.push_back(snapshots[j]);
							}
							for (const auto *site : aggregate.materialize) {
								codegen.materializations[site].push_back(plan);
							}
						}
						for (const Address &source : sources) {
							if (source.mode == Address::TEMPORARY) {
								gen->pop_temporary();
							}
						}
						gen->pop_temporary();
						for (const auto &item : aggregate.accesses) {
							codegen.scalar_accesses.insert(item.site, snapshots[item.index]);
						}
						break;
					}
					if (i + 2 == int(p_block->statements.size()) && !lv->use_conversion_assign &&
							!language->should_track_call_stack() && !language->should_track_locals() &&
							codegen.class_node && codegen.function_node && !codegen.function_node->is_static && !codegen.is_static) {
						ScalarAggregate candidate;
						candidate.local = lv;
						candidate.require_scalar_inputs = true;
						const auto *call = candidate.collect(lv->initializer)
								? candidate.borrow(codegen.class_node, p_block->statements[i + 1], codegen.script->native->get_name())
								: nullptr;
						if (call) {
							// Evaluate inputs exactly once, in source order. Preserve both
							// the original key types and the reference-slot allocation order.
							using Address = GDScriptCodeGenerator::Address;
							const Address result = codegen.add_temporary(_gdtype_from_datatype(call->type_constraint, codegen.script));
							const Address container = codegen.add_temporary(_gdtype_from_datatype(lv->initializer->type_constraint, codegen.script));
							Vector<Address> inputs;
							LocalVector<Address> values;
							for (uint32_t j = 0; j < candidate.values.size(); j++) {
								if (!candidate.keys.is_empty()) {
									const auto *dict = static_cast<const GDScriptParser::DictionaryNode *>(lv->initializer);
									inputs.push_back(dict->style == GDScriptParser::DictionaryNode::LUA_TABLE
													? codegen.add_constant(candidate.keys[j])
													: codegen.add_constant(dict->elements[j].key->reduced_value));
								}
								const Address value = _parse_expression(codegen, err, candidate.values[j]);
								if (err) {
									return err;
								}
								inputs.push_back(value);
								values.push_back(value);
							}
							Vector<Address> args;
							args.push_back(local);
							for (uint32_t j = 1; j < call->arguments.size(); j++) {
								args.push_back(_parse_expression(codegen, err, call->arguments[j]));
								if (err) {
									return err;
								}
							}
							gen->write_if_borrowable(container, local);
							using Projection = ScalarAggregate::Projection;
							LocalVector<Address> operands;
							int temporaries = 0;
							for (const Projection &part : candidate.projection) {
								Address dst;
								const bool last = operands.size() + 1 == candidate.projection.size();
								switch (part.kind) {
									case Projection::FIELD:
										dst = values[part.left];
										break;
									case Projection::PARAMETER:
										dst = args[part.left];
										break;
									case Projection::CONSTANT:
										dst = codegen.add_constant(part.constant->reduced_value);
										break;
									case Projection::LOCAL:
										dst = operands[part.left];
										break;
									case Projection::BINARY: {
										dst = result;
										if (!last) {
											GDScriptDataType type;
											type.kind = GDScriptDataType::BUILTIN;
											type.builtin_type = part.type;
											dst = codegen.add_temporary(type);
											temporaries++;
										}
										gen->write_binary_operator(dst, part.op, operands[part.left], operands[part.right]);
									} break;
								}
								if (last && part.kind != Projection::BINARY) {
									gen->write_assign(result, dst);
								}
								operands.push_back(dst);
							}
							while (temporaries > 0) {
								gen->pop_temporary();
								temporaries--;
							}
							gen->write_else();
							if (candidate.keys.is_empty()) {
								gen->write_construct_array(container, inputs);
							} else {
								gen->write_construct_dictionary(container, inputs);
							}
							gen->write_assign(local, container);
							for (const Address &value : values) {
								if (value.mode == Address::TEMPORARY) {
									gen->pop_temporary();
								}
							}
							gen->pop_temporary();
							gen->clear_temporaries();
							gen->write_call_self(result, call->function_name, args);
							gen->write_endif();
							// The adjacent expression consumes this temporary normally.
							codegen.borrowed_call = call;
							codegen.borrowed_result = result;
							break;
						}
					}
				}
#endif
				bool initialized = false;
				if (lv->initializer != nullptr) {
					GDScriptCodeGenerator::Address src_address = _parse_expression(codegen, err, lv->initializer);
					if (err) {
						return err;
					}
					if (lv->use_conversion_assign) {
						gen->write_assign_with_conversion(local, src_address);
					} else {
						gen->write_assign(local, src_address);
					}
					if (src_address.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						codegen.generator->pop_temporary();
					}
					initialized = true;
				} else if (local_type.kind == GDScriptDataType::BUILTIN || codegen.generator->is_local_dirty(local)) {
					// Initialize with default for the type. Built-in types must always be cleared (they cannot be `null`).
					// Objects and untyped variables are assigned to `null` only if the stack address has been reused and not cleared.
					codegen.generator->clear_address(local);
					initialized = true;
				}

				// Don't check `is_local_dirty()` since the variable must be assigned to `null` **on each iteration**.
				if (!initialized && p_block->is_in_loop) {
					codegen.generator->clear_address(local);
				}
			} break;
			case GDScriptParser::Node::CONSTANT: {
				// Local constants.
				const GDScriptParser::ConstantNode *lc = static_cast<const GDScriptParser::ConstantNode *>(s);
				if (!lc->initializer->is_constant) {
					_set_error("Local constant must have a constant value as initializer.", lc->initializer);
					return ERR_PARSE_ERROR;
				}

				codegen.add_local_constant(lc->identifier->name, lc->initializer->reduced_value);
			} break;
			case GDScriptParser::Node::PASS:
				// Nothing to do.
				break;
			default: {
				// Expression.
				if (s->is_expression()) {
					GDScriptCodeGenerator::Address expr = _parse_expression(codegen, err, static_cast<const GDScriptParser::ExpressionNode *>(s), true);
					if (err) {
						return err;
					}
					if (expr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
						codegen.generator->pop_temporary();
					}
				} else {
					_set_error("Compiler bug (please report): unexpected node in parse tree while parsing statement.", s); // Unreachable code.
					return ERR_INVALID_DATA;
				}
			} break;
		}

		gen->clear_temporaries();
	}

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
	while (scalar_slots > 0) {
		gen->pop_temporary();
		scalar_slots--;
	}
#endif
	if (p_add_locals && p_clear_locals) {
		_clear_block_locals(codegen, block_locals);
	}

	codegen.end_block();
	return OK;
}

GDScriptFunction *GDScriptCompiler::_parse_function(Error &r_error, GDScript *p_script, const GDScriptParser::ClassNode *p_class, const GDScriptParser::FunctionNode *p_func, bool p_for_ready, bool p_for_lambda) {
	r_error = OK;
	CodeGen codegen;
	GDScriptByteCodeGenerator *bytecode = memnew(GDScriptByteCodeGenerator);
	codegen.generator = bytecode;

	codegen.class_node = p_class;
	codegen.script = p_script;
	codegen.function_node = p_func;

	StringName func_name;
	bool is_abstract = false;
	bool is_static = false;
	MethodInfo method_info;
	Variant rpc_config;

	GDScriptDataType return_type;
	return_type.kind = GDScriptDataType::BUILTIN;
	return_type.builtin_type = Variant::NIL;

	if (p_func) {
		if (p_func->identifier) {
			func_name = p_func->identifier->name;
		} else {
			func_name = "<anonymous lambda>";
		}
		is_abstract = p_func->is_abstract;
		is_static = p_func->is_static;
		rpc_config = p_func->rpc_config;

		// TODO: `_gdtype_from_datatype()` always uses `Variant` for coroutines, so we compensate for that here.
		// Perhaps the behavior of `_gdtype_from_datatype()` should be changed instead?
		GDScriptParser::DataType type = p_func->return_type_constraint;
		type.is_coroutine = false;
		return_type = _gdtype_from_datatype(type, p_script);

		if (func_name == GDScriptLanguage::get_singleton()->strings._init) {
			// TODO: The analyzer and editor use the current class instead of `void` as the return type for `_init()`.
			// We should clear up the confusion between `new()` and `_init()` to remove the special handling here.

			GDScriptParser::DataType void_type;
			void_type.kind = GDScriptParser::DataType::BUILTIN;
			void_type.builtin_type = Variant::NIL;
			void_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;

			method_info.return_val = void_type.to_property_info(String());
		} else {
			method_info.return_val = p_func->return_type_constraint.to_property_info(String());
		}
	} else {
		if (p_for_ready) {
			func_name = "@implicit_ready";
		} else {
			func_name = "@implicit_new";
		}
	}

	codegen.function_name = func_name;
	method_info.name = func_name;

	codegen.is_static = is_static;
	if (is_abstract) {
		method_info.flags |= METHOD_FLAG_VIRTUAL_REQUIRED;
	}
	if (is_static) {
		method_info.flags |= METHOD_FLAG_STATIC;
	}

	codegen.generator->write_start(p_script, func_name, is_static, rpc_config, return_type);

	int optional_parameters = 0;
	GDScriptCodeGenerator::Address vararg_addr;

	if (p_func) {
		for (const GDScriptParser::ParameterNode *parameter : p_func->parameters) {
			GDScriptDataType par_type = _gdtype_from_datatype(parameter->type_constraint, p_script);
			uint32_t par_addr = codegen.generator->add_parameter(parameter->identifier->name, parameter->initializer != nullptr, par_type);
			codegen.parameters[parameter->identifier->name] = GDScriptCodeGenerator::Address(GDScriptCodeGenerator::Address::FUNCTION_PARAMETER, par_addr, par_type);

			method_info.arguments.push_back(parameter->type_constraint.to_property_info(parameter->identifier->name));

			if (parameter->initializer != nullptr) {
				optional_parameters++;
			}
		}

		if (p_func->is_vararg()) {
			vararg_addr = codegen.add_local(p_func->rest_parameter->identifier->name, _gdtype_from_datatype(p_func->rest_parameter->type_constraint, codegen.script));
			method_info.flags |= METHOD_FLAG_VARARG;
		}

		method_info.default_arguments.append_array(p_func->default_arg_values);
	}

	// Parse initializer if applies.
	bool is_implicit_initializer = !p_for_ready && !p_func && !p_for_lambda;
	bool is_initializer = p_func && !p_for_lambda && p_func->identifier->name == GDScriptLanguage::get_singleton()->strings._init;
	bool is_implicit_ready = !p_func && p_for_ready;

	if (!p_for_lambda && is_implicit_initializer) {
		// Initialize the default values for typed variables before anything.
		// This avoids crashes if they are accessed with validated calls before being properly initialized.
		// It may happen with out-of-order access or with `@onready` variables.
		for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
			if (member.type != GDScriptParser::ClassNode::Member::VARIABLE) {
				continue;
			}

			const GDScriptParser::VariableNode *field = member.variable;
			if (field->is_static) {
				continue;
			}

			GDScriptDataType field_type = _gdtype_from_datatype(field->type_constraint, codegen.script);
			if (field_type.has_type()) {
				codegen.generator->write_newline(field->start_line);

				GDScriptCodeGenerator::Address dst_address(GDScriptCodeGenerator::Address::MEMBER, codegen.script->member_indices[field->identifier->name].index, field_type);

				if (field_type.builtin_type == Variant::ARRAY && field_type.has_container_element_type(0)) {
					codegen.generator->write_construct_typed_array(dst_address, field_type.get_container_element_type(0), Vector<GDScriptCodeGenerator::Address>());
				} else if (field_type.builtin_type == Variant::DICTIONARY && field_type.has_container_element_types()) {
					codegen.generator->write_construct_typed_dictionary(dst_address, field_type.get_container_element_type_or_variant(0),
							field_type.get_container_element_type_or_variant(1), Vector<GDScriptCodeGenerator::Address>());
				} else if (field_type.kind == GDScriptDataType::BUILTIN) {
					codegen.generator->write_construct(dst_address, field_type.builtin_type, Vector<GDScriptCodeGenerator::Address>());
				}
				// The `else` branch is for objects, in such case we leave it as `null`.
			}
		}
	}

	if (!p_for_lambda && (is_implicit_initializer || is_implicit_ready)) {
		// Initialize class fields.
		for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
			if (member.type != GDScriptParser::ClassNode::Member::VARIABLE) {
				continue;
			}
			const GDScriptParser::VariableNode *field = member.variable;
			if (field->is_static) {
				continue;
			}

			if (field->onready != is_implicit_ready) {
				// Only initialize in `@implicit_ready()`.
				continue;
			}

			if (field->initializer) {
				codegen.generator->write_newline(field->initializer->start_line);

				GDScriptCodeGenerator::Address src_address = _parse_expression(codegen, r_error, field->initializer, false, true);
				if (r_error) {
					memdelete(codegen.generator);
					return nullptr;
				}

				GDScriptDataType field_type = _gdtype_from_datatype(field->type_constraint, codegen.script);
				GDScriptCodeGenerator::Address dst_address(GDScriptCodeGenerator::Address::MEMBER, codegen.script->member_indices[field->identifier->name].index, field_type);

				if (field->use_conversion_assign) {
					codegen.generator->write_assign_with_conversion(dst_address, src_address);
				} else {
					codegen.generator->write_assign(dst_address, src_address);
				}
				if (src_address.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
			}
		}
	}

	// Parse default argument code if applies.
	if (p_func) {
		if (optional_parameters > 0) {
			codegen.generator->start_parameters();
			for (uint32_t i = p_func->parameters.size() - optional_parameters; i < p_func->parameters.size(); i++) {
				const GDScriptParser::ParameterNode *parameter = p_func->parameters[i];
				GDScriptCodeGenerator::Address src_addr = _parse_expression(codegen, r_error, parameter->initializer);
				if (r_error) {
					memdelete(codegen.generator);
					return nullptr;
				}
				GDScriptCodeGenerator::Address dst_addr = codegen.parameters[parameter->identifier->name];
				codegen.generator->write_assign_default_parameter(dst_addr, src_addr, parameter->use_conversion_assign);
				if (src_addr.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
					codegen.generator->pop_temporary();
				}
			}
			codegen.generator->end_parameters();
		}

		// No need to reset locals at the end of the function, the stack will be cleared anyway.
		r_error = _parse_block(codegen, p_func->body, true, false);
		if (r_error) {
			memdelete(codegen.generator);
			return nullptr;
		}
	}

#ifdef DEBUG_ENABLED
	if (EngineDebugger::is_active()) {
		String signature;
		// Path.
		if (!p_script->get_script_path().is_empty()) {
			signature += p_script->get_script_path();
		}
		// Location.
		if (p_func) {
			signature += "::" + itos(p_func->body->start_line);
		} else {
			signature += "::0";
		}

		// Function and class.

		if (p_class->identifier) {
			signature += "::" + String(p_class->identifier->name) + "." + String(func_name);
		} else {
			signature += "::" + String(func_name);
		}

		if (p_for_lambda) {
			signature += "(lambda)";
		}

		codegen.generator->set_signature(signature);
	}
#endif

	if (p_func) {
		codegen.generator->set_initial_line(p_func->start_line);
	} else {
		codegen.generator->set_initial_line(0);
	}

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
	Vector<int> leaf;
	GDScriptFunction::InlineLeaf inline_leaf = GDScriptFunction::InlineLeaf::NONE;
	GDScriptLanguage *language = GDScriptLanguage::get_singleton();
	if (p_func && !p_for_lambda && !is_initializer && !is_abstract && !p_func->is_coroutine && !p_func->is_vararg() &&
			!optional_parameters && !language->should_track_call_stack() && !language->should_track_locals() &&
			p_func->body->statements.size() <= GDScriptFunction::UnboxedLoop::MAX_OPS && p_func->parameters.size() < GDScriptFunction::UnboxedLoop::MAX_SLOTS) {
		UnboxedArithmeticBuilder builder(codegen, StringName());
		leaf = builder.build_leaf(*this, p_func, return_type);
		if (!leaf.is_empty() && leaf[0] >= 0 && leaf[1] == 0) {
			inline_leaf = builder.inline_shape(p_func->parameters.size(), leaf[0]);
		}
	}
#endif

	GDScriptFunction *gd_function = codegen.generator->write_end();
#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
	gd_function->unboxed_leaf = leaf;
	gd_function->inline_leaf = inline_leaf;
#endif

	if (is_initializer) {
		p_script->initializer = gd_function;
	} else if (is_implicit_initializer) {
		p_script->implicit_initializer = gd_function;
	} else if (is_implicit_ready) {
		p_script->implicit_ready = gd_function;
	}

	if (p_func && p_func->is_vararg()) {
		gd_function->_vararg_index = vararg_addr.address;
	}

	gd_function->method_info = method_info;

	if (!is_implicit_initializer && !is_implicit_ready && !p_for_lambda) {
		p_script->member_functions[func_name] = gd_function;
		if (!bytecode->get_call_return_offsets().is_empty()) {
			pending_return_calls[func_name] = bytecode->get_call_return_offsets();
		}
	}

	memdelete(codegen.generator);

	return gd_function;
}

GDScriptFunction *GDScriptCompiler::_make_static_initializer(Error &r_error, GDScript *p_script, const GDScriptParser::ClassNode *p_class) {
	r_error = OK;
	CodeGen codegen;
	codegen.generator = memnew(GDScriptByteCodeGenerator);

	codegen.class_node = p_class;
	codegen.script = p_script;

	StringName func_name = SNAME("@static_initializer");
	bool is_static = true;
	Variant rpc_config;

	GDScriptDataType return_type;
	return_type.kind = GDScriptDataType::BUILTIN;
	return_type.builtin_type = Variant::NIL;

	codegen.function_name = func_name;
	codegen.is_static = is_static;
	codegen.generator->write_start(p_script, func_name, is_static, rpc_config, return_type);

	// The static initializer is always called on the same class where the static variables are defined,
	// so the CLASS address (current class) can be used instead of `codegen.add_constant(p_script)`.
	GDScriptCodeGenerator::Address class_addr(GDScriptCodeGenerator::Address::CLASS);

	// Initialize the default values for typed variables before anything.
	// This avoids crashes if they are accessed with validated calls before being properly initialized.
	// It may happen with out-of-order access or with `@onready` variables.
	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type != GDScriptParser::ClassNode::Member::VARIABLE) {
			continue;
		}

		const GDScriptParser::VariableNode *field = member.variable;
		if (!field->is_static) {
			continue;
		}

		GDScriptDataType field_type = _gdtype_from_datatype(field->type_constraint, codegen.script);
		if (field_type.has_type()) {
			codegen.generator->write_newline(field->start_line);

			if (field_type.builtin_type == Variant::ARRAY && field_type.has_container_element_type(0)) {
				GDScriptCodeGenerator::Address temp = codegen.add_temporary(field_type);
				codegen.generator->write_construct_typed_array(temp, field_type.get_container_element_type(0), Vector<GDScriptCodeGenerator::Address>());
				codegen.generator->write_set_static_variable(temp, class_addr, p_script->static_variables_indices[field->identifier->name].index);
				codegen.generator->pop_temporary();
			} else if (field_type.builtin_type == Variant::DICTIONARY && field_type.has_container_element_types()) {
				GDScriptCodeGenerator::Address temp = codegen.add_temporary(field_type);
				codegen.generator->write_construct_typed_dictionary(temp, field_type.get_container_element_type_or_variant(0),
						field_type.get_container_element_type_or_variant(1), Vector<GDScriptCodeGenerator::Address>());
				codegen.generator->write_set_static_variable(temp, class_addr, p_script->static_variables_indices[field->identifier->name].index);
				codegen.generator->pop_temporary();
			} else if (field_type.kind == GDScriptDataType::BUILTIN) {
				GDScriptCodeGenerator::Address temp = codegen.add_temporary(field_type);
				codegen.generator->write_construct(temp, field_type.builtin_type, Vector<GDScriptCodeGenerator::Address>());
				codegen.generator->write_set_static_variable(temp, class_addr, p_script->static_variables_indices[field->identifier->name].index);
				codegen.generator->pop_temporary();
			}
			// The `else` branch is for objects, in such case we leave it as `null`.
		}
	}

	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		// Initialize static fields.
		if (member.type != GDScriptParser::ClassNode::Member::VARIABLE) {
			continue;
		}
		const GDScriptParser::VariableNode *field = member.variable;
		if (!field->is_static) {
			continue;
		}

		if (field->initializer) {
			codegen.generator->write_newline(field->initializer->start_line);

			GDScriptCodeGenerator::Address src_address = _parse_expression(codegen, r_error, field->initializer, false, true);
			if (r_error) {
				memdelete(codegen.generator);
				return nullptr;
			}

			GDScriptDataType field_type = _gdtype_from_datatype(field->type_constraint, codegen.script);
			GDScriptCodeGenerator::Address temp = codegen.add_temporary(field_type);

			if (field->use_conversion_assign) {
				codegen.generator->write_assign_with_conversion(temp, src_address);
			} else {
				codegen.generator->write_assign(temp, src_address);
			}
			if (src_address.mode == GDScriptCodeGenerator::Address::TEMPORARY) {
				codegen.generator->pop_temporary();
			}

			codegen.generator->write_set_static_variable(temp, class_addr, p_script->static_variables_indices[field->identifier->name].index);
			codegen.generator->pop_temporary();
		}
	}

	if (p_script->has_method(GDScriptLanguage::get_singleton()->strings._static_init)) {
		codegen.generator->write_newline(p_class->start_line);
		codegen.generator->write_call(GDScriptCodeGenerator::Address(), class_addr, GDScriptLanguage::get_singleton()->strings._static_init, Vector<GDScriptCodeGenerator::Address>());
	}

#ifdef DEBUG_ENABLED
	if (EngineDebugger::is_active()) {
		String signature;
		// Path.
		if (!p_script->get_script_path().is_empty()) {
			signature += p_script->get_script_path();
		}
		// Location.
		signature += "::0";

		// Function and class.

		if (p_class->identifier) {
			signature += "::" + String(p_class->identifier->name) + "." + String(func_name);
		} else {
			signature += "::" + String(func_name);
		}

		codegen.generator->set_signature(signature);
	}
#endif

	codegen.generator->set_initial_line(p_class->start_line);

	GDScriptFunction *gd_function = codegen.generator->write_end();

	memdelete(codegen.generator);

	return gd_function;
}

Error GDScriptCompiler::_parse_setter_getter(GDScript *p_script, const GDScriptParser::ClassNode *p_class, const GDScriptParser::VariableNode *p_variable, bool p_is_setter) {
	Error err = OK;

	GDScriptParser::FunctionNode *function;

	if (p_is_setter) {
		function = p_variable->setter;
	} else {
		function = p_variable->getter;
	}

	_parse_function(err, p_script, p_class, function);

	return err;
}

// Prepares given script, and inner class scripts, for compilation. It populates class members and
// initializes method RPC info for its base classes first, then for itself, then for inner classes.
// WARNING: This function cannot initiate compilation of other classes, or it will result in
// cyclic dependency issues.
Error GDScriptCompiler::_prepare_compilation(GDScript *p_script, const GDScriptParser::ClassNode *p_class, bool p_keep_state) {
	if (parsed_classes.has(p_script)) {
		return OK;
	}

	if (parsing_classes.has(p_script)) {
		String class_name = p_class->identifier ? String(p_class->identifier->name) : p_class->fqcn;
		_set_error(vformat(R"(Cyclic class reference for "%s".)", class_name), p_class);
		return ERR_PARSE_ERROR;
	}

	parsing_classes.insert(p_script);

#ifdef DEBUG_ENABLED
	p_script->old_member_indices = p_script->member_indices;
#endif // DEBUG_ENABLED

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
	p_script->lookup_generation = 0;
#endif
	p_script->clearing = true;

	p_script->cancel_pending_functions(true);

	p_script->native = Ref<GDScriptNativeClass>();
	p_script->base = Ref<GDScript>();
	p_script->members.clear();

	// This makes possible to clear script constants and member_functions without heap-use-after-free errors.
	HashMap<StringName, Variant> constants;
	for (const KeyValue<StringName, Variant> &E : p_script->constants) {
		constants.insert(E.key, E.value);
	}
	p_script->constants.clear();
	constants.clear();
	HashMap<StringName, GDScriptFunction *> member_functions;
	for (const KeyValue<StringName, GDScriptFunction *> &E : p_script->member_functions) {
		member_functions.insert(E.key, E.value);
	}
	p_script->member_functions.clear();
	for (const KeyValue<StringName, GDScriptFunction *> &E : member_functions) {
		memdelete(E.value);
	}
	member_functions.clear();

	p_script->static_variables.clear();

	memdelete(p_script->implicit_initializer);
	memdelete(p_script->implicit_ready);
	memdelete(p_script->static_initializer);

	p_script->member_functions.clear();
	p_script->member_indices.clear();
	p_script->static_variables_indices.clear();
	p_script->static_variables.clear();
	p_script->_signals.clear();
	p_script->initializer = nullptr;
	p_script->implicit_initializer = nullptr;
	p_script->implicit_ready = nullptr;
	p_script->static_initializer = nullptr;
	p_script->rpc_config.clear();
	p_script->lambda_info.clear();

	p_script->clearing = false;

	p_script->tool = parser->is_tool();
	p_script->_is_abstract = p_class->is_abstract;

	if (p_script->local_name != StringName()) {
		if (GDScriptAnalyzer::class_exists(p_script->local_name)) {
			_set_error(vformat(R"(The class "%s" shadows a native class)", p_script->local_name), p_class);
			return ERR_ALREADY_EXISTS;
		}
	}

	GDScriptDataType base_type = _gdtype_from_datatype(p_class->base_type, p_script, false);

	if (base_type.native_type == StringName()) {
		_set_error(vformat(R"(Parser bug (please report): Empty native type in base class "%s")", p_script->path), p_class);
		return ERR_BUG;
	}

	int native_idx = GDScriptLanguage::get_singleton()->get_global_map()[base_type.native_type];

	p_script->native = GDScriptLanguage::get_singleton()->get_global_array()[native_idx];
	if (p_script->native.is_null()) {
		_set_error("Compiler bug (please report): script native type is null.", nullptr);
		return ERR_BUG;
	}

	// Inheritance
	switch (base_type.kind) {
		case GDScriptDataType::NATIVE:
			// Nothing more to do.
			break;
		case GDScriptDataType::GDSCRIPT: {
			Ref<GDScript> base = Ref<GDScript>(base_type.script_type);
			if (base.is_null()) {
				_set_error("Compiler bug (please report): base script type is null.", nullptr);
				return ERR_BUG;
			}

			if (main_script->has_class(base.ptr())) {
				RETURN_IF_ERROR(_prepare_compilation(base.ptr(), p_class->base_type.class_type, p_keep_state));
			} else if (!base->is_script_valid()) {
				String base_qualified_name = base->fully_qualified_name;
				String base_path = base->path;

				Error err = OK;
				Ref<GDScript> base_root = GDScriptCache::get_shallow_script(base_path, err, p_script->path);
				if (err) {
					_set_error(vformat(R"(Could not parse base class "%s" from "%s": %s)", base_qualified_name, base_path, error_names[err]), nullptr);
					return err;
				}
				if (base_root.is_valid()) {
					base = Ref<GDScript>(base_root->find_class(base_qualified_name));
				}
				if (base.is_null()) {
					_set_error(vformat(R"(Could not find class "%s" in "%s".)", base_qualified_name, base_path), nullptr);
					return ERR_COMPILATION_FAILED;
				}

				err = _prepare_compilation(base.ptr(), p_class->base_type.class_type, p_keep_state);
				if (err) {
					_set_error(vformat(R"(Could not populate class members of base class "%s" in "%s".)", base_qualified_name, base_path), nullptr);
					return err;
				}
			}

			p_script->base = base;
			p_script->member_indices = base->member_indices;
		} break;
		default: {
			_set_error("Parser bug (please report): invalid inheritance.", nullptr);
			return ERR_BUG;
		} break;
	}

	// Duplicate RPC information from base GDScript
	// Base script isn't valid because it should not have been compiled yet, but the reference contains relevant info.
	if (base_type.kind == GDScriptDataType::GDSCRIPT && p_script->base.is_valid()) {
		p_script->rpc_config = p_script->base->rpc_config.duplicate();
	}

	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		switch (member.type) {
			case GDScriptParser::ClassNode::Member::VARIABLE: {
				const GDScriptParser::VariableNode *variable = member.variable;
				StringName name = variable->identifier->name;

				GDScript::MemberInfo minfo;
				switch (variable->property) {
					case GDScriptParser::VariableNode::PROP_NONE:
						break; // Nothing to do.
					case GDScriptParser::VariableNode::PROP_SETGET:
						if (variable->setter_pointer != nullptr) {
							minfo.setter = variable->setter_pointer->name;
						}
						if (variable->getter_pointer != nullptr) {
							minfo.getter = variable->getter_pointer->name;
						}
						break;
					case GDScriptParser::VariableNode::PROP_INLINE:
						if (variable->setter != nullptr) {
							minfo.setter = "@" + variable->identifier->name + "_setter";
						}
						if (variable->getter != nullptr) {
							minfo.getter = "@" + variable->identifier->name + "_getter";
						}
						break;
				}

				const GDScriptParser::DataType variable_type = variable->type_constraint;
				minfo.data_type = _gdtype_from_datatype(variable_type, p_script);

				PropertyInfo prop_info = variable_type.to_property_info(name);
				PropertyInfo export_info = variable->export_info;

				if (variable->exported) {
					if (!minfo.data_type.has_type()) {
						prop_info.type = export_info.type;
						prop_info.class_name = export_info.class_name;
					}
					prop_info.hint = export_info.hint;
					prop_info.hint_string = export_info.hint_string;
					prop_info.usage = export_info.usage;
				} else {
					// Enum hint doesn't really belong to the data type information, so we don't want to add it to
					// `GDScriptParser::DataType::to_property_info()`. However, we still want to add this metadata
					// for unexported properties so they display nicely in the Remote Tree Inspector.
					if (variable_type.kind == GDScriptParser::DataType::ENUM && !variable_type.is_meta_type) {
						prop_info.hint = PROPERTY_HINT_ENUM;

						String enum_hint_string;
						bool first = true;
						for (const KeyValue<StringName, int64_t> &E : variable_type.enum_values) {
							if (first) {
								first = false;
							} else {
								enum_hint_string += ",";
							}
							enum_hint_string += E.key.string().capitalize().xml_escape();
							enum_hint_string += ":";
							enum_hint_string += String::num_int64(E.value).xml_escape();
						}

						prop_info.hint_string = enum_hint_string;
					}
				}
				prop_info.usage |= PROPERTY_USAGE_SCRIPT_VARIABLE;
				minfo.property_info = prop_info;

				if (variable->is_static) {
					minfo.index = p_script->static_variables_indices.size();
					p_script->static_variables_indices[name] = minfo;
				} else {
					minfo.index = p_script->member_indices.size();
					p_script->member_indices[name] = minfo;
					p_script->members.insert(name);
				}

#ifdef TOOLS_ENABLED
				if (variable->initializer != nullptr && variable->initializer->is_constant) {
					p_script->member_default_values[name] = variable->initializer->reduced_value;
					GDScriptCompiler::convert_to_initializer_type(p_script->member_default_values[name], variable);
				} else {
					p_script->member_default_values.erase(name);
				}
#endif
			} break;

			case GDScriptParser::ClassNode::Member::CONSTANT: {
				const GDScriptParser::ConstantNode *constant = member.constant;
				StringName name = constant->identifier->name;

				p_script->constants.insert(name, constant->initializer->reduced_value);
			} break;

			case GDScriptParser::ClassNode::Member::ENUM_VALUE: {
				const GDScriptParser::EnumNode::Value &enum_value = member.enum_value;
				StringName name = enum_value.identifier->name;

				p_script->constants.insert(name, enum_value.value);
			} break;

			case GDScriptParser::ClassNode::Member::SIGNAL: {
				const GDScriptParser::SignalNode *signal = member.signal;
				StringName name = signal->identifier->name;

				p_script->_signals[name] = signal->method_info;
			} break;

			case GDScriptParser::ClassNode::Member::ENUM: {
				const GDScriptParser::EnumNode *enum_n = member.m_enum;
				StringName name = enum_n->identifier->name;

				p_script->constants.insert(name, enum_n->dictionary);
			} break;

			case GDScriptParser::ClassNode::Member::GROUP: {
				const GDScriptParser::AnnotationNode *annotation = member.annotation;
				// Avoid name conflict. See GH-78252.
				StringName name = vformat("@group_%d_%s", p_script->members.size(), annotation->export_info.name);

				// This is not a normal member, but we need this to keep indices in order.
				GDScript::MemberInfo minfo;
				minfo.index = p_script->member_indices.size();

				PropertyInfo prop_info;
				prop_info.name = annotation->export_info.name;
				prop_info.usage = annotation->export_info.usage;
				prop_info.hint_string = annotation->export_info.hint_string;
				minfo.property_info = prop_info;

				p_script->member_indices[name] = minfo;
				p_script->members.insert(name);
			} break;

			case GDScriptParser::ClassNode::Member::FUNCTION: {
				const GDScriptParser::FunctionNode *function_n = member.function;

				Variant config = function_n->rpc_config;
				if (config.get_type() != Variant::NIL) {
					p_script->rpc_config[function_n->identifier->name] = config;
				}
			} break;
			default:
				break; // Nothing to do here.
		}
	}

	p_script->static_variables.resize(p_script->static_variables_indices.size());

	parsed_classes.insert(p_script);
	parsing_classes.erase(p_script);

	// Populate inner classes.
	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type != member.CLASS) {
			continue;
		}
		const GDScriptParser::ClassNode *inner_class = member.m_class;
		StringName name = inner_class->identifier->name;
		Ref<GDScript> &subclass = p_script->subclasses[name];
		GDScript *subclass_ptr = subclass.ptr();

		// Subclass might still be parsing, just skip it
		if (!parsing_classes.has(subclass_ptr)) {
			RETURN_IF_ERROR(_prepare_compilation(subclass_ptr, inner_class, p_keep_state));
		}

		p_script->constants.insert(name, subclass); //once parsed, goes to the list of constants
	}

	return OK;
}

Error GDScriptCompiler::_compile_class(GDScript *p_script, const GDScriptParser::ClassNode *p_class, bool p_keep_state) {
	pending_return_calls.clear();
	// Compile member functions, getters, and setters.
	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type == member.FUNCTION) {
			const GDScriptParser::FunctionNode *function = member.function;
			Error err = OK;
			_parse_function(err, p_script, p_class, function);
			if (err) {
				return err;
			}
		} else if (member.type == member.VARIABLE) {
			const GDScriptParser::VariableNode *variable = member.variable;
			if (variable->property == GDScriptParser::VariableNode::PROP_INLINE) {
				if (variable->setter != nullptr) {
					RETURN_IF_ERROR(_parse_setter_getter(p_script, p_class, variable, true));
				}
				if (variable->getter != nullptr) {
					RETURN_IF_ERROR(_parse_setter_getter(p_script, p_class, variable, false));
				}
			}
		}
	}

	{
		// Create `@implicit_new()` special function in any case.
		Error err = OK;
		_parse_function(err, p_script, p_class, nullptr);
		if (err) {
			return err;
		}
	}

	if (p_class->onready_used) {
		// Create `@implicit_ready()` special function.
		Error err = OK;
		_parse_function(err, p_script, p_class, nullptr, true);
		if (err) {
			return err;
		}
	}

	if (p_class->has_static_data) {
		Error err = OK;
		GDScriptFunction *func = _make_static_initializer(err, p_script, p_class);
		p_script->static_initializer = func;
		if (err) {
			return err;
		}
	}

#ifdef DEBUG_ENABLED

	//validate instances if keeping state

	if (p_keep_state) {
		for (GDScriptInstance &instance : p_script->instances) {
			instance.reload_members();
		}
	}
#endif //DEBUG_ENABLED

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
	// Resolve forward references after all methods are available. Only the opcode
	// changes, so jumps, exception paths and temporary addresses stay intact.
	for (const KeyValue<StringName, Vector<int>> &entry : pending_return_calls) {
		GDScriptFunction *caller = p_script->member_functions[entry.key];
		for (int offset : entry.value) {
			int *call = caller->_code_ptr + offset;
			const int count = call[1]; // Arguments followed by self and result.
			DEV_ASSERT(call[0] == GDScriptFunction::OPCODE_CALL_RETURN);
			if (call[count] != GDScriptFunction::ADDR_SELF) {
				continue;
			}
			const StringName &method = caller->_global_names_ptr[call[count + 3]];
			GDScriptFunction *const *target = p_script->member_functions.getptr(method);
			if (target && !(*target)->unboxed_leaf.is_empty() && (*target)->_argument_count == count - 2 &&
					method != SNAME("_ready") && method != SNAME("free")) {
				call[0] = GDScriptFunction::OPCODE_CALL_SELF_LEAF;
			}
		}
	}
	pending_return_calls.clear();
#endif

	has_static_data = p_class->has_static_data;

	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type != GDScriptParser::ClassNode::Member::CLASS) {
			continue;
		}
		const GDScriptParser::ClassNode *inner_class = member.m_class;
		StringName name = inner_class->identifier->name;
		GDScript *subclass = p_script->subclasses[name].ptr();

		RETURN_IF_ERROR(_compile_class(subclass, inner_class, p_keep_state));

		has_static_data = has_static_data || inner_class->has_static_data;
	}

	p_script->_static_default_init();

#ifdef DEBUG_ENABLED
	p_script->old_member_indices.clear();
#endif // DEBUG_ENABLED

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
	// Neither the script address nor its ObjectID changes on an in-place reload.
	static SafeNumeric<uint64_t> next_generation;
	p_script->lookup_generation = next_generation.increment();
#endif
	p_script->valid = true;
	return OK;
}

void GDScriptCompiler::convert_to_initializer_type(Variant &p_variant, const GDScriptParser::VariableNode *p_node) {
	// Set p_variant to the value of p_node's initializer, with the type of p_node's variable.
	GDScriptParser::DataType member_t = p_node->type_constraint;
	GDScriptParser::DataType init_t = p_node->initializer->type_constraint;
	if (member_t.is_hard_type() && init_t.is_hard_type() &&
			member_t.kind == GDScriptParser::DataType::BUILTIN && init_t.kind == GDScriptParser::DataType::BUILTIN) {
		if (Variant::can_convert_strict(init_t.builtin_type, member_t.builtin_type)) {
			const Variant *v = &p_node->initializer->reduced_value;
			Callable::CallError ce;
			Variant::construct(member_t.builtin_type, p_variant, &v, 1, ce);
		}
	}
}

void GDScriptCompiler::make_scripts(GDScript *p_script, const GDScriptParser::ClassNode *p_class, bool p_keep_state) {
	p_script->fully_qualified_name = p_class->fqcn;
	p_script->local_name = p_class->identifier ? p_class->identifier->name : StringName();
	p_script->global_name = p_class->get_global_name();
	p_script->simplified_icon_path = p_class->simplified_icon_path;

	HashMap<StringName, Ref<GDScript>> old_subclasses;

	if (p_keep_state) {
		old_subclasses = p_script->subclasses;
	}

	p_script->subclasses.clear();

	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type != GDScriptParser::ClassNode::Member::CLASS) {
			continue;
		}
		const GDScriptParser::ClassNode *inner_class = member.m_class;
		StringName name = inner_class->identifier->name;

		Ref<GDScript> subclass;

		if (old_subclasses.has(name)) {
			subclass = old_subclasses[name];
		} else {
			subclass = GDScriptLanguage::get_singleton()->get_orphan_subclass(inner_class->fqcn);
		}

		if (subclass.is_null()) {
			subclass.instantiate();
		}

		subclass->_owner = p_script;
		subclass->path = p_script->path;
		p_script->subclasses.insert(name, subclass);

		make_scripts(subclass.ptr(), inner_class, p_keep_state);
	}
}

GDScriptCompiler::FunctionLambdaInfo GDScriptCompiler::_get_function_replacement_info(GDScriptFunction *p_func, int p_index, int p_depth, GDScriptFunction *p_parent_func) {
	FunctionLambdaInfo info;
	info.function = p_func;
	info.parent = p_parent_func;
	info.script = p_func->get_script();
	info.name = p_func->get_name();
	info.line = p_func->_initial_line;
	info.index = p_index;
	info.depth = p_depth;
	info.capture_count = 0;
	info.use_self = false;
	info.arg_count = p_func->_argument_count;
	info.default_arg_count = p_func->_default_arg_count;
	info.sublambdas = _get_function_lambda_replacement_info(p_func, p_depth, p_parent_func);

	ERR_FAIL_NULL_V(info.script, info);
	GDScript::LambdaInfo *extra_info = info.script->lambda_info.getptr(p_func);
	if (extra_info != nullptr) {
		info.capture_count = extra_info->capture_count;
		info.use_self = extra_info->use_self;
	} else {
		info.capture_count = 0;
		info.use_self = false;
	}

	return info;
}

Vector<GDScriptCompiler::FunctionLambdaInfo> GDScriptCompiler::_get_function_lambda_replacement_info(GDScriptFunction *p_func, int p_depth, GDScriptFunction *p_parent_func) {
	Vector<FunctionLambdaInfo> result;
	// Only scrape the lambdas inside p_func.
	for (int i = 0; i < p_func->lambdas.size(); ++i) {
		result.push_back(_get_function_replacement_info(p_func->lambdas[i], i, p_depth + 1, p_func));
	}
	return result;
}

GDScriptCompiler::ScriptLambdaInfo GDScriptCompiler::_get_script_lambda_replacement_info(GDScript *p_script) {
	ScriptLambdaInfo info;

	if (p_script->implicit_initializer) {
		info.implicit_initializer_info = _get_function_lambda_replacement_info(p_script->implicit_initializer);
	}
	if (p_script->implicit_ready) {
		info.implicit_ready_info = _get_function_lambda_replacement_info(p_script->implicit_ready);
	}
	if (p_script->static_initializer) {
		info.static_initializer_info = _get_function_lambda_replacement_info(p_script->static_initializer);
	}

	for (const KeyValue<StringName, GDScriptFunction *> &E : p_script->member_functions) {
		info.member_function_infos.insert(E.key, _get_function_lambda_replacement_info(E.value));
	}

	for (const KeyValue<StringName, Ref<GDScript>> &KV : p_script->get_subclasses()) {
		info.subclass_info.insert(KV.key, _get_script_lambda_replacement_info(KV.value.ptr()));
	}

	return info;
}

bool GDScriptCompiler::_do_function_infos_match(const FunctionLambdaInfo &p_old_info, const FunctionLambdaInfo *p_new_info) {
	if (p_new_info == nullptr) {
		return false;
	}

	if (p_new_info->capture_count != p_old_info.capture_count || p_new_info->use_self != p_old_info.use_self) {
		return false;
	}

	int old_required_arg_count = p_old_info.arg_count - p_old_info.default_arg_count;
	int new_required_arg_count = p_new_info->arg_count - p_new_info->default_arg_count;
	if (new_required_arg_count > old_required_arg_count || p_new_info->arg_count < old_required_arg_count) {
		return false;
	}

	return true;
}

void GDScriptCompiler::_get_function_ptr_replacements(HashMap<GDScriptFunction *, GDScriptFunction *> &r_replacements, const FunctionLambdaInfo &p_old_info, const FunctionLambdaInfo *p_new_info) {
	ERR_FAIL_COND(r_replacements.has(p_old_info.function));
	if (!_do_function_infos_match(p_old_info, p_new_info)) {
		p_new_info = nullptr;
	}

	r_replacements.insert(p_old_info.function, p_new_info != nullptr ? p_new_info->function : nullptr);
	_get_function_ptr_replacements(r_replacements, p_old_info.sublambdas, p_new_info != nullptr ? &p_new_info->sublambdas : nullptr);
}

void GDScriptCompiler::_get_function_ptr_replacements(HashMap<GDScriptFunction *, GDScriptFunction *> &r_replacements, const Vector<FunctionLambdaInfo> &p_old_infos, const Vector<FunctionLambdaInfo> *p_new_infos) {
	for (int i = 0; i < p_old_infos.size(); ++i) {
		const FunctionLambdaInfo &old_info = p_old_infos[i];
		const FunctionLambdaInfo *new_info = nullptr;
		if (p_new_infos != nullptr && p_new_infos->size() == p_old_infos.size()) {
			// For now only attempt if the size is the same.
			new_info = &p_new_infos->get(i);
		}
		_get_function_ptr_replacements(r_replacements, old_info, new_info);
	}
}

void GDScriptCompiler::_get_function_ptr_replacements(HashMap<GDScriptFunction *, GDScriptFunction *> &r_replacements, const ScriptLambdaInfo &p_old_info, const ScriptLambdaInfo *p_new_info) {
	_get_function_ptr_replacements(r_replacements, p_old_info.implicit_initializer_info, p_new_info != nullptr ? &p_new_info->implicit_initializer_info : nullptr);
	_get_function_ptr_replacements(r_replacements, p_old_info.implicit_ready_info, p_new_info != nullptr ? &p_new_info->implicit_ready_info : nullptr);
	_get_function_ptr_replacements(r_replacements, p_old_info.static_initializer_info, p_new_info != nullptr ? &p_new_info->static_initializer_info : nullptr);

	for (const KeyValue<StringName, Vector<FunctionLambdaInfo>> &old_kv : p_old_info.member_function_infos) {
		_get_function_ptr_replacements(r_replacements, old_kv.value, p_new_info != nullptr ? p_new_info->member_function_infos.getptr(old_kv.key) : nullptr);
	}
	for (int i = 0; i < p_old_info.other_function_infos.size(); ++i) {
		const FunctionLambdaInfo &old_other_info = p_old_info.other_function_infos[i];
		const FunctionLambdaInfo *new_other_info = nullptr;
		if (p_new_info != nullptr && p_new_info->other_function_infos.size() == p_old_info.other_function_infos.size()) {
			// For now only attempt if the size is the same.
			new_other_info = &p_new_info->other_function_infos[i];
		}
		// Needs to be called on all old lambdas, even if there's no replacement.
		_get_function_ptr_replacements(r_replacements, old_other_info, new_other_info);
	}
	for (const KeyValue<StringName, ScriptLambdaInfo> &old_kv : p_old_info.subclass_info) {
		const ScriptLambdaInfo &old_subinfo = old_kv.value;
		const ScriptLambdaInfo *new_subinfo = p_new_info != nullptr ? p_new_info->subclass_info.getptr(old_kv.key) : nullptr;
		_get_function_ptr_replacements(r_replacements, old_subinfo, new_subinfo);
	}
}

Error GDScriptCompiler::compile(const GDScriptParser *p_parser, GDScript *p_script, bool p_keep_state) {
	err_line = -1;
	err_column = -1;
	error = "";
	parser = p_parser;
	main_script = p_script;
	const GDScriptParser::ClassNode *root = parser->get_tree();

	source = p_script->get_path();

	ScriptLambdaInfo old_lambda_info = _get_script_lambda_replacement_info(p_script);

	// Create scripts for subclasses beforehand so they can be referenced
	make_scripts(p_script, root, p_keep_state);

	main_script->_owner = nullptr;
	RETURN_IF_ERROR(_prepare_compilation(main_script, parser->get_tree(), p_keep_state));

	RETURN_IF_ERROR(_compile_class(main_script, root, p_keep_state));

	ScriptLambdaInfo new_lambda_info = _get_script_lambda_replacement_info(p_script);

	HashMap<GDScriptFunction *, GDScriptFunction *> func_ptr_replacements;
	_get_function_ptr_replacements(func_ptr_replacements, old_lambda_info, &new_lambda_info);
	main_script->_recurse_replace_function_ptrs(func_ptr_replacements);

	if (has_static_data && !root->annotated_static_unload) {
		GDScriptCache::add_static_script(p_script);
	}

	Error err = GDScriptCache::finish_compiling(main_script->path);
	if (err) {
		_set_error(R"(Failed to compile depended scripts.)", nullptr);
	}
	return err;
}

String GDScriptCompiler::get_error() const {
	return error;
}

int GDScriptCompiler::get_error_line() const {
	return err_line;
}

int GDScriptCompiler::get_error_column() const {
	return err_column;
}

GDScriptCompiler::GDScriptCompiler() {
}

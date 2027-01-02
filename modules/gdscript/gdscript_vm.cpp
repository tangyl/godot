/**************************************************************************/
/*  gdscript_vm.cpp                                                       */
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

#include "gdscript.h"
#include "gdscript_function.h"
#include "gdscript_lambda_callable.h"

#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/profiling/profiling.h"
#include "core/variant/array_storage.h"

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED) && !defined(GODOT_USE_TRACY) && !defined(GODOT_USE_PERFETTO) && !defined(GODOT_USE_INSTRUMENTS)
#define GDSCRIPT_DIRECT_LEAF
#if defined(__cpp_rtti) || defined(_CPPRTTI)
#define GDSCRIPT_CALL_SITE_CACHE
#include <typeinfo>
#endif
#include "core/core_string_names.h"
#include "scene/2d/node_2d.h"
#include "scene/main/scene_tree.h"
#include "scene/scene_string_names.h"
#endif

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED) && !defined(_3D_DISABLED)
#include "core/core_string_names.h"
#include "core/object/object_db_batch.h"
#include "scene/3d/node_3d.h"

// Only specialize the exact native type. A native subclass or GDExtension
// may provide its own binding or intercept get/set before the native access.
static _FORCE_INLINE_ Node3D *get_exact_node_3d(Object *p_object) {
	if (!p_object || &p_object->get_gdtype() != &Node3D::get_gdtype_static()) {
		return nullptr;
	}
	Node3D *node = static_cast<Node3D *>(p_object);
	if (node->has_extension_instance()) {
		return nullptr;
	}
	ScriptInstance *instance = node->get_script_instance();
	return (!instance || instance->get_language() == GDScriptLanguage::get_singleton()) ? node : nullptr;
}

static _FORCE_INLINE_ bool can_publish_position(const Variant &p_target, const GDType *p_node_type, bool p_grouped) {
	// A process group's access rights depend on the current caller, so
	// never share a cached decision with or between group executions.
	const uint64_t id = VariantInternal::get_object_id(&p_target);
	if (!p_grouped && ObjectDBBatch::PositionEligibility::contains(id)) {
		return true;
	}
	Object *object = VariantInternalAccessor<Object *>::get(&p_target);
	if (&object->get_gdtype() != p_node_type) {
		return false;
	}
	Node3D *node = static_cast<Node3D *>(object);
	if ((p_grouped && !node->is_accessible_from_caller_thread()) || node->get_script_instance() ||
			node->has_extension_instance() || !node->is_inside_tree() || node->is_local_transform_notification_enabled()) {
		return false;
	}
	if (!p_grouped) {
		ObjectDBBatch::PositionEligibility::remember(id);
	}
	return true;
}

// Validate every node in the native segment before writing. They must be
// in the tree on the main thread, with no synchronous hooks that could
// replace a later target, change the source, or reenter the script.
static _NO_INLINE_ bool publish_node_positions(Variant &p_targets, Variant &p_source, int64_t p_count, int p_start, int &r_rejected, const ArrayStorage::Step *p_steps = nullptr, int p_size = 0) {
	if (p_count <= 0) {
		return true;
	}
	if (!Thread::is_main_thread() || p_targets.get_type() != Variant::ARRAY) {
		return false;
	}
	const Array &actors = VariantInternalAccessor<Array>::get(&p_targets);
	if (actors.get_typed_builtin() != Variant::OBJECT || actors.get_typed_class_name() != SNAME("Node3D") ||
			actors.size() < p_count) {
		return false;
	}
	const Vector3 *positions = ArrayStorage::borrow_vector3_data(p_source, p_count);
	if (!positions) {
		return false;
	}
	const Span<Variant> targets = actors.span();
	const bool grouped = Node::is_group_processing();
	if (!grouped && !is_current_thread_safe_for_nodes()) {
		return false;
	}

	// The array hint only remembers where a batch was rejected.
	// Hash collisions and recycled array
	// addresses can only change which current element gets checked first.
	struct Rejection {
		uintptr_t key = 0;
		int index = -1;
	};
	static Rejection rejections[64];
	const uintptr_t key = reinterpret_cast<uintptr_t>(actors.id());
	Rejection &hint = rejections[(key >> 4) % 64];
	const GDType *node_type = &Node3D::get_gdtype_static();
	int limit = int(p_count);
	if (!p_start && hint.key == key && hint.index >= 0) {
		const int i = hint.index;
		if (i < limit && (!ObjectDBBatch::validate_non_ref_objects(targets.ptr() + i, 1) || !can_publish_position(targets[i], node_type, grouped))) {
			limit = i;
		} else {
			// The node recovered, was replaced or left this iteration range.
			hint.index = -1;
		}
	}

	// Bound lookahead after a callback. Scanning the whole remaining
	// array at each rejection would repeatedly check the same tail.
	for (int first = p_start; first < limit;) {
		const int end = first + MIN(256, limit - first);
		// Do not walk an already validated hot prefix a second time.
		// Group access is caller-dependent, so always check those nodes.
		int cached = 0;
		if (!ObjectDBBatch::validate_non_ref_objects(targets.ptr() + first, end - first, grouped ? nullptr : &cached)) {
			return false;
		}
		for (int i = first + cached; i < end; i++) {
			if (!can_publish_position(targets[i], node_type, grouped)) {
				if (!p_start) {
					hint = { key, i };
				}
				limit = i;
				break;
			}
		}
		first = end;
	}
	if (limit == p_start) {
		r_rejected = limit;
		return false;
	}
	if (p_steps) {
		// Full preflight, but only compute the yet-unprocessed safe span.
		if (!ArrayStorage::try_program(p_steps, p_size, p_count, p_start, limit)) {
			return false;
		}
		// A writable buffer may have detached. The program never changes
		// length or representation, and cannot run script. Never replay it.
		positions = ArrayStorage::borrow_vector3_data(p_source, p_count);
		DEV_ASSERT(positions);
	}
	// Preserve ordering and duplicates, propagation to children, the
	// deferred transform notification list and interpolation bookkeeping.
	for (int i = p_start; i < limit; i++) {
		VariantInternalAccessor<Node3D *>::get(&targets[i])->set_position(positions[i]);
	}
	if (limit < p_count) {
		r_rejected = limit;
		return false; // Continue at the first unprocessed element.
	}
	return true;
}

// No array, Object pointer, resolved method or eligibility result lives
// across a callback. The back edge carries only an index and a budget in
// this call frame. Reentrant calls have their own independent state.
struct PositionSegments {
	int start = 0;
	int retries = 0;

	_NO_INLINE_ int fallback(Variant *p_stack, const int *p_begin, int p_rejected);
};

int PositionSegments::fallback(Variant *p_stack, const int *p_begin, int p_rejected) {
	if (p_rejected < 0) {
		// A structural miss (bounds, representation, live references etc.)
		// runs the rest of the original loop with no further attempts.
		retries = 0;
	} else if (!start) {
		// Bound the cost of dense callbacks, including adjacent failures.
		retries = 8;
	}
	const int next = p_rejected < 0 ? start : p_rejected;
	start = 0;
	if (!next) {
		return 0; // Execute the original loop header.
	}
	// Run the original loop body at next. The hidden bound was copied by
	// the compiler and must not be reevaluated after script mutations.
	const bool range = p_begin[0] == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE;
	const int iterator = range ? 5 : 3;
	DEV_ASSERT(range || p_begin[0] == GDScriptFunction::OPCODE_ITERATE_BEGIN_INT);
	DEV_ASSERT((p_begin[1] & GDScriptFunction::ADDR_TYPE_MASK) == 0);
	DEV_ASSERT((p_begin[iterator] & GDScriptFunction::ADDR_TYPE_MASK) == 0);
	Variant *counter_slot = &p_stack[p_begin[1]];
	Variant *iterator_slot = &p_stack[p_begin[iterator]];
	VariantInternal::initialize(counter_slot, Variant::INT);
	*VariantInternal::get_int(counter_slot) = next;
	VariantInternal::initialize(iterator_slot, Variant::INT);
	*VariantInternal::get_int(iterator_slot) = next;
	return range ? 7 : 5;
}
#endif // !DEBUG_ENABLED && !TOOLS_ENABLED && !_3D_DISABLED

#ifdef GDSCRIPT_CALL_SITE_CACHE
// A native subclass or an extension can replace the binding. Only bypass
// ClassDB for the exact native type and a known script implementation.
static _FORCE_INLINE_ Node2D *get_exact_node_2d(Object *p_object) {
	if (&p_object->get_gdtype() != &Node2D::get_gdtype_static()) {
		return nullptr;
	}
	Node2D *node = static_cast<Node2D *>(p_object);
	if (node->has_extension_instance()) {
		return nullptr;
	}
	ScriptInstance *instance = node->get_script_instance();
	return (!instance || typeid(*instance) == typeid(GDScriptInstance)) ? node : nullptr;
}
#endif

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED) && (!defined(_3D_DISABLED) || defined(GDSCRIPT_CALL_SITE_CACHE))
// Named accesses must offer scripts the same interception as Object::get/set.
// Keep temporary Variants out of the computed-goto dispatch scope.
template <typename T>
static _FORCE_INLINE_ Variant get_node_position(T *p_node, const StringName &p_name) {
	Variant ret;
	if (ScriptInstance *instance = p_node->get_script_instance()) {
		if (instance->get(p_name, ret)) {
			return ret;
		}
	}
	return p_node->get_position();
}

template <typename T>
static _FORCE_INLINE_ void set_node_position(T *p_node, const StringName &p_name, const Variant &p_value) {
	ScriptInstance *instance = p_node->get_script_instance();
	if (instance && instance->set(p_name, p_value)) {
		return;
	}
	// A script callback can modify the RHS if it aliases a member slot.
	using V = decltype(p_node->get_position());
	if (unlikely(p_value.get_type() != GetTypeInfo<V>::VARIANT_TYPE)) {
		ClassDB::set_property(p_node, p_name, p_value);
		return;
	}
	p_node->set_position(VariantInternalAccessor<V>::get(&p_value));
}

static _FORCE_INLINE_ Variant get_object_position(Object *p_object, const StringName &p_name) {
#ifdef GDSCRIPT_CALL_SITE_CACHE
	if (Node2D *node = get_exact_node_2d(p_object)) {
		return get_node_position(node, p_name);
	}
#endif
#ifndef _3D_DISABLED
	if (Node3D *node = get_exact_node_3d(p_object)) {
		return get_node_position(node, p_name);
	}
#endif
	return p_object->get(p_name);
}
#endif

static _FORCE_INLINE_ void copy_validated_result(Variant *p_target, const Variant *p_result) {
	// Leave type changes and any associated cleanup to Variant.
	const Variant::Type type = p_result->get_type();
	if (type == Variant::INT && p_target->get_type() == Variant::INT) {
		*VariantInternal::get_int(p_target) = *VariantInternal::get_int(p_result);
	} else if (type == Variant::FLOAT && p_target->get_type() == Variant::FLOAT) {
		*VariantInternal::get_float(p_target) = *VariantInternal::get_float(p_result);
	} else {
		*p_target = *p_result;
	}
}

#ifdef DEBUG_ENABLED

static bool _profile_count_as_native(const Object *p_base_obj, const StringName &p_methodname) {
	if (!p_base_obj) {
		return false;
	}
	StringName cname = p_base_obj->get_class_name();
	if ((p_methodname == "new" && cname == "GDScript") || p_methodname == "call") {
		return false;
	}
	return ClassDB::class_exists(cname) && ClassDB::has_method(cname, p_methodname, false);
}

static String _get_element_type(Variant::Type builtin_type, const StringName &native_type, const Ref<Script> &script_type) {
	if (script_type.is_valid() && script_type->is_valid()) {
		return GDScript::debug_get_script_name(script_type);
	} else if (native_type != StringName()) {
		return native_type.operator String();
	} else {
		return Variant::get_type_name(builtin_type);
	}
}

static String _get_var_type(const Variant *p_var) {
	String basestr;

	if (p_var->get_type() == Variant::OBJECT) {
		bool was_freed;
		Object *bobj = p_var->get_validated_object_with_check(was_freed);
		if (!bobj) {
			if (was_freed) {
				basestr = "previously freed";
			} else {
				basestr = "null instance";
			}
		} else {
			if (bobj->is_class_ptr(GDScriptNativeClass::get_class_ptr_static())) {
				basestr = Object::cast_to<GDScriptNativeClass>(bobj)->get_name();
			} else {
				basestr = bobj->get_class();
				if (bobj->get_script_instance()) {
					basestr += " (" + GDScript::debug_get_script_name(bobj->get_script_instance()->get_script()) + ")";
				}
			}
		}

	} else {
		if (p_var->get_type() == Variant::ARRAY) {
			basestr = "Array";
			const Array *p_array = VariantInternal::get_array(p_var);
			if (p_array->is_typed()) {
				basestr += "[" + _get_element_type((Variant::Type)p_array->get_typed_builtin(), p_array->get_typed_class_name(), p_array->get_typed_script()) + "]";
			}
		} else if (p_var->get_type() == Variant::DICTIONARY) {
			basestr = "Dictionary";
			const Dictionary *p_dictionary = VariantInternal::get_dictionary(p_var);
			if (p_dictionary->is_typed()) {
				basestr += "[" + _get_element_type((Variant::Type)p_dictionary->get_typed_key_builtin(), p_dictionary->get_typed_key_class_name(), p_dictionary->get_typed_key_script()) +
						", " + _get_element_type((Variant::Type)p_dictionary->get_typed_value_builtin(), p_dictionary->get_typed_value_class_name(), p_dictionary->get_typed_value_script()) + "]";
			}
		} else {
			basestr = Variant::get_type_name(p_var->get_type());
		}
	}

	return basestr;
}

void GDScriptFunction::_profile_native_call(uint64_t p_t_taken, const String &p_func_name, const String &p_instance_class_name) {
	HashMap<String, Profile::NativeProfile>::Iterator inner_prof = profile.native_calls.find(p_func_name);
	if (inner_prof) {
		inner_prof->value.call_count += 1;
	} else {
		String sig = vformat("%s::0::%s%s%s", get_script()->get_script_path(), p_instance_class_name, p_instance_class_name.is_empty() ? "" : ".", p_func_name);
		inner_prof = profile.native_calls.insert(p_func_name, Profile::NativeProfile{ 1, 0, sig });
	}
	inner_prof->value.total_time += p_t_taken;
}

#endif // DEBUG_ENABLED

Variant GDScriptFunction::_get_default_variant_for_data_type(const GDScriptDataType &p_data_type) {
	if (p_data_type.kind == GDScriptDataType::BUILTIN) {
		if (p_data_type.builtin_type == Variant::ARRAY) {
			Array array;
			// Typed array.
			if (p_data_type.has_container_element_type(0)) {
				const GDScriptDataType &element_type = p_data_type.get_container_element_type(0);
				array.set_typed(element_type.builtin_type, element_type.native_type, element_type.script_type);
			}

			return array;
		} else if (p_data_type.builtin_type == Variant::DICTIONARY) {
			Dictionary dict;
			// Typed dictionary.
			if (p_data_type.has_container_element_types()) {
				const GDScriptDataType &key_type = p_data_type.get_container_element_type_or_variant(0);
				const GDScriptDataType &value_type = p_data_type.get_container_element_type_or_variant(1);
				dict.set_typed(key_type.builtin_type, key_type.native_type, key_type.script_type, value_type.builtin_type, value_type.native_type, value_type.script_type);
			}

			return dict;
		} else {
			Callable::CallError ce;
			Variant variant;
			Variant::construct(p_data_type.builtin_type, variant, nullptr, 0, ce);

			ERR_FAIL_COND_V(ce.error != Callable::CallError::CALL_OK, Variant());

			return variant;
		}
	}

	return Variant();
}

String GDScriptFunction::_get_call_error(const String &p_where, const Variant **p_argptrs, int p_argcount, const Variant &p_ret, const Callable::CallError &p_err) const {
	switch (p_err.error) {
		case Callable::CallError::CALL_OK:
			return String();
		case Callable::CallError::CALL_ERROR_INVALID_METHOD:
			if (p_ret.get_type() == Variant::STRING && !p_ret.operator String().is_empty()) {
				return "Invalid call " + p_where + ": " + p_ret.operator String();
			}
			return "Invalid call. Nonexistent " + p_where + ".";
		case Callable::CallError::CALL_ERROR_INVALID_ARGUMENT:
			ERR_FAIL_INDEX_V_MSG(p_err.argument, p_argcount, "Bug: Invalid call error argument index.", "Bug: Invalid call error argument index.");
			ERR_FAIL_NULL_V_MSG(p_argptrs[p_err.argument], "Bug: Argument is null pointer.", "Bug: Argument is null pointer.");
			// Handle the Object to Object case separately as we don't have further class details.
#ifdef DEBUG_ENABLED
			if (p_err.expected == Variant::OBJECT && p_argptrs[p_err.argument]->get_type() == p_err.expected) {
				return "Invalid type in " + p_where + ". The Object-derived class of argument " + itos(p_err.argument + 1) + " (" + _get_var_type(p_argptrs[p_err.argument]) + ") is not a subclass of the expected argument class.";
			}
			if (p_err.expected == Variant::ARRAY && p_argptrs[p_err.argument]->get_type() == p_err.expected) {
				return "Invalid type in " + p_where + ". The array of argument " + itos(p_err.argument + 1) + " (" + _get_var_type(p_argptrs[p_err.argument]) + ") does not have the same element type as the expected typed array argument.";
			}
			if (p_err.expected == Variant::DICTIONARY && p_argptrs[p_err.argument]->get_type() == p_err.expected) {
				return "Invalid type in " + p_where + ". The dictionary of argument " + itos(p_err.argument + 1) + " (" + _get_var_type(p_argptrs[p_err.argument]) + ") does not have the same element type as the expected typed dictionary argument.";
			}
#endif // DEBUG_ENABLED
			return "Invalid type in " + p_where + ". Cannot convert argument " + itos(p_err.argument + 1) + " from " + Variant::get_type_name(p_argptrs[p_err.argument]->get_type()) + " to " + Variant::get_type_name(Variant::Type(p_err.expected)) + ".";
		case Callable::CallError::CALL_ERROR_TOO_MANY_ARGUMENTS:
		case Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS:
			return "Invalid call to " + p_where + ". Expected " + itos(p_err.expected) + " argument(s).";
		case Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL:
			return "Attempt to call " + p_where + " on a null instance.";
		case Callable::CallError::CALL_ERROR_METHOD_NOT_CONST:
			return "Attempt to call " + p_where + " on a const instance.";
	}
	return "Bug: Invalid call error code " + itos(p_err.error) + ".";
}

String GDScriptFunction::_get_callable_call_error(const String &p_where, const Callable &p_callable, const Variant **p_argptrs, int p_argcount, const Variant &p_ret, const Callable::CallError &p_err) const {
	Vector<Variant> binds;
	p_callable.get_bound_arguments_ref(binds);

	int args_unbound = p_callable.get_unbound_arguments_count();

	if (p_argcount - args_unbound < 0) {
		return "Callable unbinds " + itos(args_unbound) + " arguments, but called with " + itos(p_argcount);
	} else {
		Vector<const Variant *> argptrs;
		argptrs.resize(p_argcount - args_unbound + binds.size());
		for (int i = 0; i < p_argcount - args_unbound; i++) {
			argptrs.write[i] = p_argptrs[i];
		}
		for (int i = 0; i < binds.size(); i++) {
			argptrs.write[i + p_argcount - args_unbound] = &binds[i];
		}
		return _get_call_error(p_where, (const Variant **)argptrs.ptr(), argptrs.size(), p_ret, p_err);
	}
}

void (*type_init_function_table[])(Variant *) = {
	nullptr, // NIL (shouldn't be called).
	&VariantInitializer<bool>::init, // BOOL.
	&VariantInitializer<int64_t>::init, // INT.
	&VariantInitializer<double>::init, // FLOAT.
	&VariantInitializer<String>::init, // STRING.
	&VariantInitializer<Vector2>::init, // VECTOR2.
	&VariantInitializer<Vector2i>::init, // VECTOR2I.
	&VariantInitializer<Rect2>::init, // RECT2.
	&VariantInitializer<Rect2i>::init, // RECT2I.
	&VariantInitializer<Vector3>::init, // VECTOR3.
	&VariantInitializer<Vector3i>::init, // VECTOR3I.
	&VariantInitializer<Transform2D>::init, // TRANSFORM2D.
	&VariantInitializer<Vector4>::init, // VECTOR4.
	&VariantInitializer<Vector4i>::init, // VECTOR4I.
	&VariantInitializer<Plane>::init, // PLANE.
	&VariantInitializer<Quaternion>::init, // QUATERNION.
	&VariantInitializer<AABB>::init, // AABB.
	&VariantInitializer<Basis>::init, // BASIS.
	&VariantInitializer<Transform3D>::init, // TRANSFORM3D.
	&VariantInitializer<Projection>::init, // PROJECTION.
	&VariantInitializer<Color>::init, // COLOR.
	&VariantInitializer<StringName>::init, // STRING_NAME.
	&VariantInitializer<NodePath>::init, // NODE_PATH.
	&VariantInitializer<RID>::init, // RID.
	&VariantInitializer<Object *>::init, // OBJECT.
	&VariantInitializer<Callable>::init, // CALLABLE.
	&VariantInitializer<Signal>::init, // SIGNAL.
	&VariantInitializer<Dictionary>::init, // DICTIONARY.
	&VariantInitializer<Array>::init, // ARRAY.
	&VariantInitializer<PackedByteArray>::init, // PACKED_BYTE_ARRAY.
	&VariantInitializer<PackedInt32Array>::init, // PACKED_INT32_ARRAY.
	&VariantInitializer<PackedInt64Array>::init, // PACKED_INT64_ARRAY.
	&VariantInitializer<PackedFloat32Array>::init, // PACKED_FLOAT32_ARRAY.
	&VariantInitializer<PackedFloat64Array>::init, // PACKED_FLOAT64_ARRAY.
	&VariantInitializer<PackedStringArray>::init, // PACKED_STRING_ARRAY.
	&VariantInitializer<PackedVector2Array>::init, // PACKED_VECTOR2_ARRAY.
	&VariantInitializer<PackedVector3Array>::init, // PACKED_VECTOR3_ARRAY.
	&VariantInitializer<PackedColorArray>::init, // PACKED_COLOR_ARRAY.
	&VariantInitializer<PackedVector4Array>::init, // PACKED_VECTOR4_ARRAY.
};

#if defined(__GNUC__) || defined(__clang__)
#define OPCODES_TABLE \
	static const void *switch_table_ops[] = { \
		&&OPCODE_OPERATOR, \
		&&OPCODE_OPERATOR_VALIDATED, \
		&&OPCODE_ADD_VECTOR3, \
		&&OPCODE_SCALE_VECTOR3, \
		&&OPCODE_LEAF_RECURRENCE, \
		&&OPCODE_PUBLISH_POSITIONS, \
		&&OPCODE_ARRAY_LOOP, \
		&&OPCODE_ITERATE_POSITION, \
		&&OPCODE_UNBOXED_LOOP, \
		&&OPCODE_ADD_SCALED_VECTOR3, \
		&&OPCODE_GET_PACKED_VECTOR3, \
		&&OPCODE_SET_PACKED_VECTOR3, \
		&&OPCODE_ADD_PACKED_VECTOR3, \
		&&OPCODE_TYPE_TEST_BUILTIN, \
		&&OPCODE_TYPE_TEST_ARRAY, \
		&&OPCODE_TYPE_TEST_DICTIONARY, \
		&&OPCODE_TYPE_TEST_NATIVE, \
		&&OPCODE_TYPE_TEST_SCRIPT, \
		&&OPCODE_SET_KEYED, \
		&&OPCODE_SET_KEYED_VALIDATED, \
		&&OPCODE_SET_INDEXED_VALIDATED, \
		&&OPCODE_GET_KEYED, \
		&&OPCODE_GET_KEYED_VALIDATED, \
		&&OPCODE_GET_INDEXED_VALIDATED, \
		&&OPCODE_SET_NAMED, \
		&&OPCODE_SET_NAMED_VALIDATED, \
		&&OPCODE_GET_NAMED, \
		&&OPCODE_GET_NAMED_VALIDATED, \
		&&OPCODE_SET_MEMBER, \
		&&OPCODE_GET_MEMBER, \
		&&OPCODE_SET_STATIC_VARIABLE, \
		&&OPCODE_GET_STATIC_VARIABLE, \
		&&OPCODE_ASSIGN, \
		&&OPCODE_ASSIGN_NULL, \
		&&OPCODE_ASSIGN_TRUE, \
		&&OPCODE_ASSIGN_FALSE, \
		&&OPCODE_ASSIGN_TYPED_BUILTIN, \
		&&OPCODE_ASSIGN_TYPED_ARRAY, \
		&&OPCODE_ASSIGN_TYPED_DICTIONARY, \
		&&OPCODE_ASSIGN_TYPED_NATIVE, \
		&&OPCODE_ASSIGN_TYPED_SCRIPT, \
		&&OPCODE_CAST_TO_BUILTIN, \
		&&OPCODE_CAST_TO_NATIVE, \
		&&OPCODE_CAST_TO_SCRIPT, \
		&&OPCODE_CONSTRUCT, \
		&&OPCODE_CONSTRUCT_VALIDATED, \
		&&OPCODE_CONSTRUCT_ARRAY, \
		&&OPCODE_CONSTRUCT_TYPED_ARRAY, \
		&&OPCODE_CONSTRUCT_DICTIONARY, \
		&&OPCODE_CONSTRUCT_TYPED_DICTIONARY, \
		&&OPCODE_CALL, \
		&&OPCODE_CALL_RETURN, \
		&&OPCODE_CALL_SELF_LEAF, \
		&&OPCODE_CALL_ASYNC, \
		&&OPCODE_CALL_UTILITY, \
		&&OPCODE_CALL_UTILITY_VALIDATED, \
		&&OPCODE_CALL_GDSCRIPT_UTILITY, \
		&&OPCODE_CALL_BUILTIN_TYPE_VALIDATED, \
		&&OPCODE_CALL_SELF_BASE, \
		&&OPCODE_CALL_METHOD_BIND, \
		&&OPCODE_CALL_METHOD_BIND_RET, \
		&&OPCODE_CALL_BUILTIN_STATIC, \
		&&OPCODE_CALL_NATIVE_STATIC, \
		&&OPCODE_CALL_NATIVE_STATIC_VALIDATED_RETURN, \
		&&OPCODE_CALL_NATIVE_STATIC_VALIDATED_NO_RETURN, \
		&&OPCODE_CALL_METHOD_BIND_VALIDATED_RETURN, \
		&&OPCODE_CALL_SET_POSITION_VALIDATED, \
		&&OPCODE_CALL_METHOD_BIND_VALIDATED_NO_RETURN, \
		&&OPCODE_AWAIT, \
		&&OPCODE_AWAIT_RESUME, \
		&&OPCODE_CREATE_LAMBDA, \
		&&OPCODE_CREATE_SELF_LAMBDA, \
		&&OPCODE_JUMP, \
		&&OPCODE_JUMP_IF, \
		&&OPCODE_JUMP_IF_NOT, \
		&&OPCODE_JUMP_TO_DEF_ARGUMENT, \
		&&OPCODE_JUMP_IF_NOT_BORROWABLE, \
		&&OPCODE_JUMP_IF_SHARED, \
		&&OPCODE_RETURN, \
		&&OPCODE_RETURN_TYPED_BUILTIN, \
		&&OPCODE_RETURN_TYPED_ARRAY, \
		&&OPCODE_RETURN_TYPED_DICTIONARY, \
		&&OPCODE_RETURN_TYPED_NATIVE, \
		&&OPCODE_RETURN_TYPED_SCRIPT, \
		&&OPCODE_ITERATE_BEGIN, \
		&&OPCODE_ITERATE_BEGIN_INT, \
		&&OPCODE_ITERATE_BEGIN_FLOAT, \
		&&OPCODE_ITERATE_BEGIN_VECTOR2, \
		&&OPCODE_ITERATE_BEGIN_VECTOR2I, \
		&&OPCODE_ITERATE_BEGIN_VECTOR3, \
		&&OPCODE_ITERATE_BEGIN_VECTOR3I, \
		&&OPCODE_ITERATE_BEGIN_STRING, \
		&&OPCODE_ITERATE_BEGIN_DICTIONARY, \
		&&OPCODE_ITERATE_BEGIN_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_BYTE_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_INT32_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_INT64_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_FLOAT32_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_FLOAT64_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_STRING_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_VECTOR2_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_VECTOR3_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_COLOR_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_VECTOR4_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_OBJECT, \
		&&OPCODE_ITERATE_BEGIN_RANGE, \
		&&OPCODE_ITERATE, \
		&&OPCODE_ITERATE_INT, \
		&&OPCODE_ITERATE_FLOAT, \
		&&OPCODE_ITERATE_VECTOR2, \
		&&OPCODE_ITERATE_VECTOR2I, \
		&&OPCODE_ITERATE_VECTOR3, \
		&&OPCODE_ITERATE_VECTOR3I, \
		&&OPCODE_ITERATE_STRING, \
		&&OPCODE_ITERATE_DICTIONARY, \
		&&OPCODE_ITERATE_ARRAY, \
		&&OPCODE_ITERATE_PACKED_BYTE_ARRAY, \
		&&OPCODE_ITERATE_PACKED_INT32_ARRAY, \
		&&OPCODE_ITERATE_PACKED_INT64_ARRAY, \
		&&OPCODE_ITERATE_PACKED_FLOAT32_ARRAY, \
		&&OPCODE_ITERATE_PACKED_FLOAT64_ARRAY, \
		&&OPCODE_ITERATE_PACKED_STRING_ARRAY, \
		&&OPCODE_ITERATE_PACKED_VECTOR2_ARRAY, \
		&&OPCODE_ITERATE_PACKED_VECTOR3_ARRAY, \
		&&OPCODE_ITERATE_PACKED_COLOR_ARRAY, \
		&&OPCODE_ITERATE_PACKED_VECTOR4_ARRAY, \
		&&OPCODE_ITERATE_OBJECT, \
		&&OPCODE_ITERATE_RANGE, \
		&&OPCODE_STORE_GLOBAL, \
		&&OPCODE_STORE_NAMED_GLOBAL, \
		&&OPCODE_TYPE_ADJUST_BOOL, \
		&&OPCODE_TYPE_ADJUST_INT, \
		&&OPCODE_TYPE_ADJUST_FLOAT, \
		&&OPCODE_TYPE_ADJUST_STRING, \
		&&OPCODE_TYPE_ADJUST_VECTOR2, \
		&&OPCODE_TYPE_ADJUST_VECTOR2I, \
		&&OPCODE_TYPE_ADJUST_RECT2, \
		&&OPCODE_TYPE_ADJUST_RECT2I, \
		&&OPCODE_TYPE_ADJUST_VECTOR3, \
		&&OPCODE_TYPE_ADJUST_VECTOR3I, \
		&&OPCODE_TYPE_ADJUST_TRANSFORM2D, \
		&&OPCODE_TYPE_ADJUST_VECTOR4, \
		&&OPCODE_TYPE_ADJUST_VECTOR4I, \
		&&OPCODE_TYPE_ADJUST_PLANE, \
		&&OPCODE_TYPE_ADJUST_QUATERNION, \
		&&OPCODE_TYPE_ADJUST_AABB, \
		&&OPCODE_TYPE_ADJUST_BASIS, \
		&&OPCODE_TYPE_ADJUST_TRANSFORM3D, \
		&&OPCODE_TYPE_ADJUST_PROJECTION, \
		&&OPCODE_TYPE_ADJUST_COLOR, \
		&&OPCODE_TYPE_ADJUST_STRING_NAME, \
		&&OPCODE_TYPE_ADJUST_NODE_PATH, \
		&&OPCODE_TYPE_ADJUST_RID, \
		&&OPCODE_TYPE_ADJUST_OBJECT, \
		&&OPCODE_TYPE_ADJUST_CALLABLE, \
		&&OPCODE_TYPE_ADJUST_SIGNAL, \
		&&OPCODE_TYPE_ADJUST_DICTIONARY, \
		&&OPCODE_TYPE_ADJUST_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_BYTE_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_INT32_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_INT64_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_FLOAT32_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_FLOAT64_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_STRING_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_VECTOR2_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_VECTOR3_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_COLOR_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_VECTOR4_ARRAY, \
		&&OPCODE_ASSERT, \
		&&OPCODE_BREAKPOINT, \
		&&OPCODE_LINE, \
		&&OPCODE_OPERATOR_VALIDATED_ASSIGN, \
		&&OPCODE_NUMERIC_PAIR, \
		&&OPCODE_GET_NAMED_PAIR, \
		&&OPCODE_GET_NAMED_VECTOR2, \
		&&OPCODE_END \
	}; \
	static_assert(std_size(switch_table_ops) == (OPCODE_END + 1), "Opcodes in jump table aren't the same as opcodes in enum.");

#define OPCODE(m_op) \
	m_op:
#define OPCODE_WHILE(m_test)
#define OPCODES_END \
	OPSEXIT:
#define OPCODES_OUT \
	OPSOUT:
#define OPCODE_SWITCH(m_test) goto *switch_table_ops[m_test];

#ifdef DEBUG_ENABLED
#define DISPATCH_OPCODE \
	last_opcode = _code_ptr[ip]; \
	goto *switch_table_ops[last_opcode]
#else // !DEBUG_ENABLED
#define DISPATCH_OPCODE goto *switch_table_ops[_code_ptr[ip]]
#endif // DEBUG_ENABLED

#define OPCODE_BREAK goto OPSEXIT
#define OPCODE_OUT goto OPSOUT
#else // !(defined(__GNUC__) || defined(__clang__))
#define OPCODES_TABLE
#define OPCODE(m_op) case m_op:
#define OPCODE_WHILE(m_test) while (m_test)
#define OPCODES_END
#define OPCODES_OUT
#define DISPATCH_OPCODE continue

#ifdef _MSC_VER
#define OPCODE_SWITCH(m_test) \
	__assume(m_test <= OPCODE_END); \
	switch (m_test)
#else // !_MSC_VER
#define OPCODE_SWITCH(m_test) switch (m_test)
#endif // _MSC_VER

#define OPCODE_BREAK break
#define OPCODE_OUT break
#endif // defined(__GNUC__) || defined(__clang__)

// Helpers for VariantInternal methods in macros.
#define OP_GET_BOOL get_bool
#define OP_GET_INT get_int
#define OP_GET_FLOAT get_float
#define OP_GET_VECTOR2 get_vector2
#define OP_GET_VECTOR2I get_vector2i
#define OP_GET_VECTOR3 get_vector3
#define OP_GET_VECTOR3I get_vector3i
#define OP_GET_RECT2 get_rect2
#define OP_GET_VECTOR4 get_vector4
#define OP_GET_VECTOR4I get_vector4i
#define OP_GET_RECT2I get_rect2i
#define OP_GET_QUATERNION get_quaternion
#define OP_GET_COLOR get_color
#define OP_GET_STRING get_string
#define OP_GET_STRING_NAME get_string_name
#define OP_GET_NODE_PATH get_node_path
#define OP_GET_CALLABLE get_callable
#define OP_GET_SIGNAL get_signal
#define OP_GET_ARRAY get_array
#define OP_GET_DICTIONARY get_dictionary
#define OP_GET_PACKED_BYTE_ARRAY get_byte_array
#define OP_GET_PACKED_INT32_ARRAY get_int32_array
#define OP_GET_PACKED_INT64_ARRAY get_int64_array
#define OP_GET_PACKED_FLOAT32_ARRAY get_float32_array
#define OP_GET_PACKED_FLOAT64_ARRAY get_float64_array
#define OP_GET_PACKED_STRING_ARRAY get_string_array
#define OP_GET_PACKED_VECTOR2_ARRAY get_vector2_array
#define OP_GET_PACKED_VECTOR3_ARRAY get_vector3_array
#define OP_GET_PACKED_COLOR_ARRAY get_color_array
#define OP_GET_PACKED_VECTOR4_ARRAY get_vector4_array
#define OP_GET_TRANSFORM3D get_transform
#define OP_GET_TRANSFORM2D get_transform2d
#define OP_GET_PROJECTION get_projection
#define OP_GET_PLANE get_plane
#define OP_GET_AABB get_aabb
#define OP_GET_BASIS get_basis
#define OP_GET_RID get_rid

#define METHOD_CALL_ON_NULL_VALUE_ERROR(method_pointer) "Cannot call method '" + (method_pointer)->get_name() + "' on a null value."
#define METHOD_CALL_ON_FREED_INSTANCE_ERROR(method_pointer) "Cannot call method '" + (method_pointer)->get_name() + "' on a previously freed instance."

#ifdef GDSCRIPT_DIRECT_LEAF
// Only these exact engine classes use the ordinary Object::callp path.
// Native subclasses, extension instances and RefCounted owners keep dispatch.
static _FORCE_INLINE_ bool can_call_leaf_directly(Object *p_owner) {
	if (!p_owner) {
		return false;
	}
	const GDType *type = &p_owner->get_gdtype();
	return type == &Node::get_gdtype_static() || type == &Node2D::get_gdtype_static() ||
#ifndef _3D_DISABLED
			type == &Node3D::get_gdtype_static() ||
#endif
			type == &SceneTree::get_gdtype_static();
}
#endif

#ifdef GDSCRIPT_DIRECT_LEAF
// Inline the typed expression in the caller's opcode handler. No arithmetic
// register file or second interpreter is needed. Read every operand before
// touching the result, which may alias an argument.
// Keep this shared arithmetic evaluator out of the dispatch loop. Forcing
// both copies into call() also changes code generation for unrelated opcodes.
_NO_INLINE_ bool GDScriptFunction::_try_inline_leaf(Variant **p_args, Variant &r_result) const {
	const int *types = unboxed_leaf.ptr() + 2;
	const Variant *a = p_args[0];
	const Variant *b = p_args[1];
	const bool product = inline_leaf == InlineLeaf::ADD_PRODUCT || inline_leaf == InlineLeaf::SUBTRACT_PRODUCT;
	if (unlikely(a->get_type() != types[0] || b->get_type() != types[1] || (product && p_args[2]->get_type() != types[2]))) {
		return false;
	}

	const bool subtract = inline_leaf == InlineLeaf::SUBTRACT || inline_leaf == InlineLeaf::SUBTRACT_PRODUCT;
	if (types[0] == Variant::INT) {
		const uint64_t lhs = *VariantInternal::get_int(a);
		uint64_t rhs = *VariantInternal::get_int(b);
		if (product) {
			rhs *= uint64_t(*VariantInternal::get_int(p_args[2]));
		}
		const uint64_t result = inline_leaf == InlineLeaf::MULTIPLY ? lhs * rhs : (subtract ? lhs - rhs : lhs + rhs);
		VariantInternal::initialize(&r_result, Variant::INT);
		*VariantInternal::get_int(&r_result) = int64_t(result);
	} else if (types[0] == Variant::FLOAT) {
		const double lhs = *VariantInternal::get_float(a);
		double rhs = *VariantInternal::get_float(b);
		if (product) {
			rhs *= *VariantInternal::get_float(p_args[2]);
		}
		const double result = inline_leaf == InlineLeaf::MULTIPLY ? lhs * rhs : (subtract ? lhs - rhs : lhs + rhs);
		VariantInternal::initialize(&r_result, Variant::FLOAT);
		*VariantInternal::get_float(&r_result) = result;
	} else {
		const Vector3 lhs = *VariantInternal::get_vector3(a);
		Vector3 result;
		if (inline_leaf == InlineLeaf::MULTIPLY) {
			result = lhs * *VariantInternal::get_float(b);
		} else {
			Vector3 rhs = *VariantInternal::get_vector3(b);
			if (product) {
				rhs *= *VariantInternal::get_float(p_args[2]);
			}
			result = subtract ? lhs - rhs : lhs + rhs;
		}
		VariantInternal::initialize(&r_result, Variant::VECTOR3);
		*VariantInternal::get_vector3(&r_result) = result;
	}
	return true;
}
#endif

// Scratch space is local to an arithmetic region. Native slots are loaded
// at entry or defined by an earlier instruction, and never own references.
struct GDScriptArithmeticRegisters {
	using Loop = GDScriptFunction::UnboxedLoop;
	uint64_t integers[Loop::MAX_SLOTS];
	double floats[Loop::MAX_SLOTS];
	// Vector3's default constructor clears all three components, even for
	// unused registers. Each register is loaded or defined before its first
	// read, so materialize a Vector3 only when performing an operation.
	struct VectorSlot {
		real_t x;
		real_t y;
		real_t z;

		_FORCE_INLINE_ Vector3 get() const {
			return Vector3(x, y, z);
		}

		_FORCE_INLINE_ void set(const Vector3 &p_value) {
			x = p_value.x;
			y = p_value.y;
			z = p_value.z;
		}
	};
	VectorSlot vectors[Loop::MAX_SLOTS];

	_FORCE_INLINE_ void load(int p_slot, int p_type, const Variant *p_source) {
		switch (p_type) {
			case Variant::INT:
				integers[p_slot] = *VariantInternal::get_int(p_source);
				break;
			case Variant::FLOAT:
				floats[p_slot] = *VariantInternal::get_float(p_source);
				break;
			case Variant::VECTOR3:
				vectors[p_slot].set(*VariantInternal::get_vector3(p_source));
				break;
		}
	}

	_FORCE_INLINE_ void execute(const int *p_first, const int *p_limit) {
		for (const int *ins = p_first; ins < p_limit; ins += Loop::OP_WORDS) {
			const int d = ins[1];
			const int a = ins[2];
			const int b = ins[3];
			switch (ins[0]) {
				// Unsigned arithmetic keeps the low 64 bits without signed overflow.
				case Loop::IADD:
					integers[d] = integers[a] + integers[b];
					break;
				case Loop::ISUB:
					integers[d] = integers[a] - integers[b];
					break;
				case Loop::IMUL:
					integers[d] = integers[a] * integers[b];
					break;
				case Loop::FADD:
					floats[d] = floats[a] + floats[b];
					break;
				case Loop::FSUB:
					floats[d] = floats[a] - floats[b];
					break;
				case Loop::FMUL:
					floats[d] = floats[a] * floats[b];
					break;
				case Loop::VADD:
					vectors[d].set(vectors[a].get() + vectors[b].get());
					break;
				case Loop::VSUB:
					vectors[d].set(vectors[a].get() - vectors[b].get());
					break;
				case Loop::VSCALE:
					vectors[d].set(vectors[a].get() * floats[b]);
					break;
			}
		}
	}
};

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
_NO_INLINE_ bool GDScriptFunction::_try_call_unboxed(Object *p_ref_owner, const Variant **p_args, Variant &r_result) const {
	GDScriptArithmeticRegisters regs;
	const int *program = unboxed_leaf.ptr();
	const int *cursor = program + 2;
	for (int i = 0; i < _argument_count; i++) {
		const int type = *cursor++;
		if (unlikely(p_args[i]->get_type() != type)) {
			return false;
		}
		regs.load(i + 1, type, p_args[i]);
	}
	// Reference-counted owners can observe construction and destruction of
	// self. Hold the same reference, after argument binding and through return
	// materialization, without constructing the rest of the Variant frame.
	// A null Object still gets an OBJECT tag and requires cleanup. Only pin real owners.
	Variant self = p_ref_owner ? Variant(p_ref_owner) : Variant();
	for (int i = 0; i < program[1]; i++, cursor += 2) {
		const Variant *value = &_constants_ptr[cursor[1]];
		regs.load(cursor[0], value->get_type(), value);
	}
	const int *end = program + unboxed_leaf.size();
	int result = program[0];
	if (result < 0) {
		// Terminal integer if/else. Signed comparisons, including above
		// 2^53, and only the selected arm's arithmetic is evaluated.
		const int64_t lhs = int64_t(regs.integers[cursor[1]]);
		const int64_t rhs = int64_t(regs.integers[cursor[2]]);
		bool take;
		switch (cursor[0]) {
			case Variant::OP_EQUAL:
				take = lhs == rhs;
				break;
			case Variant::OP_NOT_EQUAL:
				take = lhs != rhs;
				break;
			case Variant::OP_LESS:
				take = lhs < rhs;
				break;
			case Variant::OP_LESS_EQUAL:
				take = lhs <= rhs;
				break;
			case Variant::OP_GREATER:
				take = lhs > rhs;
				break;
			case Variant::OP_GREATER_EQUAL:
				take = lhs >= rhs;
				break;
			default:
				CRASH_NOW();
		}
		const int *first = cursor + 6;
		const int *second = first + cursor[3];
		result = cursor[take ? 4 : 5];
		cursor = take ? first : second;
		if (take) {
			end = second;
		}
	}
	regs.execute(cursor, end);
	VariantInternal::initialize(&r_result, return_type.builtin_type);
	if (return_type.builtin_type == Variant::INT) {
		*VariantInternal::get_int(&r_result) = int64_t(regs.integers[result]);
	} else if (return_type.builtin_type == Variant::FLOAT) {
		*VariantInternal::get_float(&r_result) = regs.floats[result];
	} else {
		*VariantInternal::get_vector3(&r_result) = regs.vectors[result].get();
	}
	return true;
}
#endif

// Keep native scratch space off the normal VM call frame. No Variant or
// reference-counted operand can be observed between entry and write-back.
static _NO_INLINE_ void execute_unboxed_loop(Variant **p_bases, int64_t p_count, const int *p_bindings, int p_binding_count, int p_prefix_words, const int *p_end) {
	using Loop = GDScriptFunction::UnboxedLoop;
	const int *body = p_bindings + p_binding_count * Loop::BINDING_WORDS;
	GDScriptArithmeticRegisters regs;
	for (const int *b = p_bindings; b < body; b += Loop::BINDING_WORDS) {
		const Variant *src = &p_bases[b[0] >> GDScriptFunction::ADDR_BITS][b[0] & GDScriptFunction::ADDR_MASK];
		regs.load(b[2], b[1], src);
	}
	const int *repeat = body + p_prefix_words;
	if (p_prefix_words > 0) {
		regs.execute(body, repeat);
	}

	// One accumulation with an invariant increment can stay in a C++ local
	// throughout. Keep every rounded addition instead of multiplying by the count.
	if (p_end - repeat == Loop::OP_WORDS && repeat[1] == repeat[2] && repeat[1] != repeat[3] && repeat[3] != 0 &&
			(repeat[0] == Loop::FADD || repeat[0] == Loop::VADD)) {
		if (repeat[0] == Loop::FADD) {
			double value = regs.floats[repeat[1]];
			const double delta = regs.floats[repeat[3]];
			for (int64_t i = 0; i < p_count; i++) {
				value += delta;
			}
			regs.floats[repeat[1]] = value;
		} else {
			Vector3 value = regs.vectors[repeat[1]].get();
			const Vector3 delta = regs.vectors[repeat[3]].get();
			for (int64_t i = 0; i < p_count; i++) {
				value += delta;
			}
			regs.vectors[repeat[1]].set(value);
		}
	} else {
		for (int64_t i = 0; i < p_count; i++) {
			regs.integers[0] = i;
			regs.execute(repeat, p_end);
		}
	}
	for (const int *b = p_bindings; b < body; b += Loop::BINDING_WORDS) {
		if (!b[3]) {
			continue;
		}
		Variant *dst = &p_bases[GDScriptFunction::ADDR_TYPE_STACK][b[0] & GDScriptFunction::ADDR_MASK];
		switch (b[1]) {
			case Variant::INT:
				*VariantInternal::get_int(dst) = int64_t(regs.integers[b[2]]);
				break;
			case Variant::FLOAT:
				*VariantInternal::get_float(dst) = regs.floats[b[2]];
				break;
			case Variant::VECTOR3:
				*VariantInternal::get_vector3(dst) = regs.vectors[b[2]].get();
				break;
		}
	}
}

// Resolve against the live receiver once, never cache a function across a call.
// Only callback-free expressions with the exact numeric signature qualify.
GDScriptFunction::InlineLeaf GDScriptFunction::_resolve_loop_leaf(GDScriptInstance *p_instance, Variant **p_bases, int p_depth, int p_method, int p_element, bool p_scaled) const {
#ifdef GDSCRIPT_DIRECT_LEAF
	const Variant &self = p_bases[ADDR_TYPE_STACK][ADDR_STACK_SELF];
	if (!p_instance || p_depth >= MAX_CALL_DEPTH || self.get_type() != Variant::OBJECT) {
		return InlineLeaf::NONE;
	}
	Object *owner = VariantInternalAccessor<Object *>::get(&self);
	if (!can_call_leaf_directly(owner) || owner->get_script_instance() != p_instance ||
			p_instance->script.ptr() != _script || !_script->valid) {
		return InlineLeaf::NONE;
	}
	GDScriptFunction *const *entry = _script->member_functions.getptr(_global_names_ptr[p_method]);
	if (!entry || (*entry)->unboxed_leaf.is_empty() || (*entry)->_argument_count != (p_scaled ? 3 : 2) ||
			int((*entry)->return_type.builtin_type) != p_element) {
		return InlineLeaf::NONE;
	}
	const int *types = (*entry)->unboxed_leaf.ptr() + 2;
	const int factor = p_element == Variant::INT ? Variant::INT : Variant::FLOAT;
	if (types[0] != p_element || types[1] != p_element || (p_scaled && types[2] != factor)) {
		return InlineLeaf::NONE;
	}
	return (*entry)->inline_leaf;
#else
	return InlineLeaf::NONE;
#endif
}

_NO_INLINE_ bool GDScriptFunction::_try_leaf_recurrence(GDScriptInstance *p_instance, Variant **p_bases, const int *p_code, int p_depth) const {
	// All operands are typed locals or parameters. No writes before all
	// guards pass, so a miss resumes the original loop at iteration zero.
	Variant *stack = p_bases[ADDR_TYPE_STACK];
	const Variant &count = stack[p_code[1] & ADDR_MASK];
	Variant &dst = stack[p_code[2] & ADDR_MASK];
	const Variant &src = stack[p_code[3] & ADDR_MASK];
	const bool scaled = p_code[5] == 3;
	const Variant *scale = scaled ? &stack[p_code[4] & ADDR_MASK] : nullptr;
	const Variant::Type type = dst.get_type();
	if (count.get_type() != Variant::INT || src.get_type() != type || &dst == &src ||
			(scaled && (&dst == scale || scale->get_type() != (type == Variant::INT ? Variant::INT : Variant::FLOAT)))) {
		return false;
	}
	const int64_t n = *VariantInternal::get_int(&count);
	if (n <= 0) {
		return true;
	}
	const InlineLeaf shape = _resolve_loop_leaf(p_instance, p_bases, p_depth, p_code[6], type, scaled);
	if (shape == InlineLeaf::NONE || shape == InlineLeaf::MULTIPLY) {
		return false;
	}
	const bool subtract = shape == InlineLeaf::SUBTRACT || shape == InlineLeaf::SUBTRACT_PRODUCT;
	if (type == Variant::INT) {
		// Integer leaves already use arithmetic modulo 2^64.
		uint64_t delta = uint64_t(*VariantInternal::get_int(&src)) * uint64_t(n);
		if (scaled) {
			delta *= uint64_t(*VariantInternal::get_int(scale));
		}
		const uint64_t value = *VariantInternal::get_int(&dst);
		*VariantInternal::get_int(&dst) = int64_t(subtract ? value - delta : value + delta);
		return true;
	}
	// Keep floating-point additions in source order, with one rounded
	// product and one rounded update per iteration. No multiplication by n.
	auto accumulate = [n, subtract](auto &r_value, const auto &p_delta) {
		auto value = r_value;
		if (subtract) {
			for (int64_t i = 0; i < n; i++) {
				value -= p_delta;
			}
		} else {
			for (int64_t i = 0; i < n; i++) {
				value += p_delta;
			}
		}
		r_value = value;
	};
	if (type == Variant::FLOAT) {
		double delta = *VariantInternal::get_float(&src);
		if (scaled) {
			delta *= *VariantInternal::get_float(scale);
		}
		accumulate(*VariantInternal::get_float(&dst), delta);
		return true;
	}
	if (type == Variant::VECTOR3) {
		Vector3 delta = *VariantInternal::get_vector3(&src);
		if (scaled) {
			delta *= *VariantInternal::get_float(scale);
		}
		accumulate(*VariantInternal::get_vector3(&dst), delta);
		return true;
	}
	return false;
}

// Counter and iterator are locals, not pooled temporaries. A prior loop
// in the same frame can leave the last reference to a user object in one
// of them. Let the real loop header release it before doing any batch work.
// The compiler emits these guards only for "for i in n" and "range(n)".
static _FORCE_INLINE_ bool can_skip_loop_header(const Variant *p_stack, const int *p_begin) {
	const bool range = p_begin[0] == GDScriptFunction::OPCODE_ITERATE_BEGIN_RANGE;
	if (!range && p_begin[0] != GDScriptFunction::OPCODE_ITERATE_BEGIN_INT) {
		return false;
	}
	auto trivial_slot = [p_stack](int p_address) {
		if ((p_address & GDScriptFunction::ADDR_TYPE_MASK) != 0) {
			return false;
		}
		const Variant::Type type = p_stack[p_address].get_type();
		return type == Variant::NIL || type == Variant::INT;
	};
	return trivial_slot(p_begin[1]) && trivial_slot(p_begin[range ? 5 : 3]);
}

// Skipping the body also skips writes to its temporary slots. Overwriting
// a retained reference there could run user code before the first node write.
// Inspect the live frame so that branches and loop back edges are covered.
// Keep the original bytecode in charge of exactly when to release references.
_FORCE_INLINE_ bool GDScriptFunction::_may_skip_loop_temporaries(const Variant *p_stack, const Variant *p_source) const {
	if (_first_pooled_temporary) {
		for (int i = _first_pooled_temporary; i < _stack_size; i++) {
			switch (p_stack[i].get_type()) {
				case Variant::ARRAY:
					// A ternary selecting the position array can leave a second
					// reference here. The source local or member keeps that exact
					// array alive, and publication still requires native Vector3 data.
					if (p_source && p_source->get_type() == Variant::ARRAY &&
							VariantInternal::get_array(p_source)->is_same_instance(*VariantInternal::get_array(&p_stack[i]))) {
						break;
					}
					return false;
				case Variant::OBJECT:
				case Variant::DICTIONARY:
				case Variant::CALLABLE:
					return false;
				default:
					break;
			}
		}
	}
	return true;
}

// Keep array plan scratch space and method resolution off ordinary VM frames.
// The compiler emits this instruction only for non-debug builds.
_NO_INLINE_ bool GDScriptFunction::_try_array_program(GDScriptInstance *p_instance, Variant **p_bases, const int *p_code, int p_depth, int p_start, int &r_rejected) const {
	auto operand = [p_bases](int p_address) -> Variant * {
		return &p_bases[(p_address & ADDR_TYPE_MASK) >> ADDR_BITS][p_address & ADDR_MASK];
	};
	const Variant *count = operand(p_code[1]);
	const int last = 4 + 6 * (p_code[2] - 1);
	const bool publish = p_code[last + 3] == ARRAY_PUBLISH_POSITION;
	const int size = p_code[2] - int(publish);
	if (!can_skip_loop_header(p_bases[ADDR_TYPE_STACK], p_code + last + 6) ||
			!_may_skip_loop_temporaries(p_bases[ADDR_TYPE_STACK], publish ? operand(p_code[last + 1]) : nullptr)) {
		return false;
	}
	ArrayStorage::Step steps[ArrayStorage::MAX_STEPS];
	for (int i = 0; i < size; i++) {
		const int offset = 4 + 6 * i;
		Variant *dst = operand(p_code[offset]);
		Variant *src = operand(p_code[offset + 1]);
		Variant *scale = operand(p_code[offset + 2]);
		using Loop = ArrayStorage::Loop;
		steps[i] = { dst, src, scale, Loop(p_code[offset + 3]), p_code[offset + 4] };
		const int method = p_code[offset + 5];
		if (method < 0) {
			continue;
		}
		const bool scaled = steps[i].op == Loop::ADD_SCALED;
		const InlineLeaf shape = _resolve_loop_leaf(p_instance, p_bases, p_depth, method, steps[i].element, scaled);
		if (shape == (scaled ? InlineLeaf::SUBTRACT_PRODUCT : InlineLeaf::SUBTRACT)) {
			steps[i].op = scaled ? Loop::SUBTRACT_SCALED : Loop::SUBTRACT;
		} else if (shape != (scaled ? InlineLeaf::ADD_PRODUCT : InlineLeaf::ADD)) {
			return false;
		}
	}
	if (count->get_type() != Variant::INT) {
		return false;
	}
	const int64_t iterations = *VariantInternal::get_int(count);
	if (publish) {
#if defined(GDSCRIPT_DIRECT_LEAF) && !defined(_3D_DISABLED)
		return publish_node_positions(*operand(p_code[last]), *operand(p_code[last + 1]), iterations, p_start, r_rejected, steps, size);
#else
		return false;
#endif
	}
	return ArrayStorage::try_program(steps, size, iterations);
}

// Initialize a new stack slot without dispatching through Variant::reference.
// Only used for exact, trivially copyable, inline builtin arguments.
template <typename T>
static _FORCE_INLINE_ void initialize_value_argument(Variant *p_dst, const Variant *p_src) {
	static_assert(std::is_trivially_copyable_v<T> && VariantInternalAccessor<T>::is_local);
	memnew_placement(p_dst, Variant);
	VariantInitializer<T>::init(p_dst);
	VariantInternalAccessor<T>::set(p_dst, VariantInternalAccessor<T>::get(p_src));
}

// The compiler emits pairs only for two consecutive validated operations
// sharing a typed numeric temporary. Their address words remain untouched.
static _FORCE_INLINE_ int execute_numeric_pair(Variant **p_bases, const int *p_code) {
	using Function = GDScriptFunction;
	using Pair = Function::NumericPair;
	const auto slot = [p_bases](int p_address) -> Variant * {
		return p_bases[(p_address & Function::ADDR_TYPE_MASK) >> Function::ADDR_BITS] + (p_address & Function::ADDR_MASK);
	};

	const Pair pair = Pair(p_code[4]);
	const Variant *a = slot(p_code[1]);
	const Variant *b = slot(p_code[2]);
	Variant *mid = slot(p_code[3]);
	// The dependent operand can be on either side. Read the remaining
	// value only after writing mid, since both inputs may refer to it.
	const bool left = p_code[6] == p_code[3];
	const Variant *c = slot(left ? p_code[7] : p_code[6]);
	Variant *dst = slot(p_code[8]);

	if (pair == Pair::FLOAT_MUL_ADD || pair == Pair::FLOAT_ADD_MUL) {
		const double x = *VariantInternal::get_float(a);
		const double y = *VariantInternal::get_float(b);
		const bool multiply_first = pair == Pair::FLOAT_MUL_ADD;
		// Preserve the stock evaluator's NaN payload choice. The original
		// second operator remains independently executable.
		if (unlikely(!Math::is_finite(x) || !Math::is_finite(y) || (c != mid && !Math::is_finite(*VariantInternal::get_float(c))))) {
			const Variant::Operator op = multiply_first ? Variant::OP_MULTIPLY : Variant::OP_ADD;
			Variant::get_validated_operator_evaluator(op, Variant::FLOAT, Variant::FLOAT)(a, b, mid);
			return 5;
		}
		// Keep both binary64 rounding points even with FMA contraction.
		const volatile double rounded = multiply_first ? x * y : x + y;
		const double first = rounded;
		*VariantInternal::get_float(mid) = first;
		const double other = *VariantInternal::get_float(c);
		const double lhs = left ? first : other;
		const double rhs = left ? other : first;
		*VariantInternal::get_float(dst) = multiply_first ? lhs + rhs : lhs * rhs;
	} else {
		// Match the low 64 bits without signed overflow.
		const uint64_t x = *VariantInternal::get_int(a);
		const uint64_t y = *VariantInternal::get_int(b);
		const uint64_t first = pair == Pair::MUL_ADD ? x * y : (pair == Pair::AND_ADD ? x & y : x + y);
		*VariantInternal::get_int(mid) = int64_t(first);
		const uint64_t other = *VariantInternal::get_int(c);
		const uint64_t result = pair == Pair::ADD_MUL ? first * other : (pair == Pair::ADD_AND ? first & other : first + other);
		*VariantInternal::get_int(dst) = int64_t(result);
	}

	if (p_code[5] == Function::OPCODE_OPERATOR_VALIDATED_ASSIGN) {
		copy_validated_result(slot(p_code[11]), dst);
		return 13;
	}
	return 10;
}

Variant GDScriptFunction::call(GDScriptInstance *p_instance, const Variant **p_args, int p_argcount, Callable::CallError &r_err, CallState *p_state) {
	GodotProfileZoneScript(this, source, name, name, _initial_line);

	OPCODES_TABLE;

	if (!_code_ptr) {
		return _get_default_variant_for_data_type(return_type);
	}

	r_err.error = Callable::CallError::CALL_OK;

	static thread_local int call_depth = 0;
	if (unlikely(++call_depth > MAX_CALL_DEPTH)) {
		call_depth--;
#ifdef DEBUG_ENABLED
		String err_file;
		if (p_instance && ObjectDB::get_instance(p_instance->owner_id) != nullptr && p_instance->script->is_valid() && !p_instance->script->path.is_empty()) {
			err_file = p_instance->script->path;
		} else if (_script) {
			err_file = _script->path;
		}
		if (err_file.is_empty()) {
			err_file = "<built-in>";
		}
		String err_func = name;
		if (p_instance && ObjectDB::get_instance(p_instance->owner_id) != nullptr && p_instance->script->is_valid() && p_instance->script->local_name != StringName()) {
			err_func = p_instance->script->local_name.operator String() + "." + err_func;
		}
		int err_line = _initial_line;
		const char *err_text = "Stack overflow. Check for infinite recursion in your script.";
		_err_print_error(err_func.utf8().get_data(), err_file.utf8().get_data(), err_line, err_text, false, ERR_HANDLER_SCRIPT);
		GDScriptLanguage::get_singleton()->debug_break(err_text, false);
#endif
		return _get_default_variant_for_data_type(return_type);
	}

	Variant retvalue;
	Variant *stack = nullptr;
	Variant **instruction_args = nullptr;
	int defarg = 0;
#if defined(GDSCRIPT_DIRECT_LEAF) && !defined(_3D_DISABLED)
	PositionSegments segments;
#endif

	uint32_t alloca_size = 0;
	GDScript *script;
	int ip = 0;
	int line = _initial_line;

#ifdef GDSCRIPT_CALL_SITE_CACHE
	// Object::get/set offer the script instance the first chance at a
	// property, ahead of native bindings and extension hooks. Only bypass
	// that path for a declared plain field of the exact implementation.
	struct PlainField {
		static _FORCE_INLINE_ GDScriptInstance *receiver(Object *p_object) {
			ScriptInstance *si = p_object->get_script_instance();
			if (!si || typeid(*si) != typeid(GDScriptInstance)) {
				return nullptr;
			}
			GDScriptInstance *instance = static_cast<GDScriptInstance *>(si);
			GDScript *cls = instance->script.ptr();
			if (!cls || !cls->valid || !cls->lookup_generation) {
				return nullptr;
			}
			return instance;
		}

		static _FORCE_INLINE_ int lookup(GDScriptInstance *instance, const StringName &p_name) {
			GDScript *cls = instance->script.ptr();
			// Cache only metadata. A reload changes the generation. The
			// instance and its storage are obtained anew on every access.
			struct Entry {
				uint64_t generation;
				const void *name;
				int slot;
				Variant::Type type;
			};
			static thread_local Entry entries[64] = {};
			const uint64_t generation = cls->lookup_generation;
			const void *name_key = p_name.data_unique_pointer();
			// Give a name slot four lanes for alternating receiver classes.
			Entry &entry = entries[((uintptr_t(&p_name) / sizeof(StringName)) & 15) * 4 + (generation & 3)];
			if (unlikely(entry.generation != generation || entry.name != name_key)) {
				const GDScript::MemberInfo *info = cls->member_indices.getptr(p_name);
				// A negative entry only sends the access to Object. Never
				// cache an accessor result or an instance's current value.
				if (info && !info->setter && !info->getter &&
						(info->data_type.kind == GDScriptDataType::BUILTIN || !info->data_type.has_type())) {
					entry = { generation, name_key, info->index, info->data_type.has_type() ? info->data_type.builtin_type : Variant::NIL };
				} else {
					entry = { generation, name_key, -1, Variant::NIL };
				}
			}

			const int slot = entry.slot;
			if (unlikely(slot < 0 || uint64_t(slot) >= uint64_t(instance->members.size()))) {
				return -1;
			}
			const Variant &field = instance->members[slot];
			// An untyped field may change between any two accesses.
			const Variant::Type type = field.get_type();
			if (unlikely(entry.type != Variant::NIL && entry.type != type)) {
				return -1;
			}
			if (type != Variant::INT && type != Variant::FLOAT && type != Variant::VECTOR2 && type != Variant::VECTOR3 && type != Variant::BOOL) {
				return -1;
			}
			return slot;
		}

		// The generator verified the instruction layout. Only the operator
		// cache and the values at this invocation can invalidate the pair.
		static _NO_INLINE_ int read_pair(Object *p_object, const int *p_code, const StringName *p_names, Variant *p_stack) {
			constexpr int op_words = 7 + sizeof(Variant::ValidatedOperatorEvaluator) / sizeof(int);
			const bool arithmetic = p_code[4] == OPCODE_OPERATOR;
			uint64_t delta = 0;
			if (arithmetic) {
				// Preserve first-use initialization and mismatched signatures.
				if (p_code[9] != ((Variant::INT << 8) | Variant::INT) || p_stack[p_code[6]].get_type() != Variant::INT) {
					return 0;
				}
				const uint64_t rhs = *VariantInternal::get_int(&p_stack[p_code[6]]);
				delta = p_code[8] == Variant::OP_ADD ? rhs : uint64_t(0) - rhs;
			}
			const int *assign = p_code + 4 + (arithmetic ? op_words : 0);
			const int *next = assign + (arithmetic ? 8 : 6);
			const int first = p_code[2];
			const int result = arithmetic ? p_code[7] : first;
			// Cleared scratch slots must already be empty. No assignment or
			// clear may drop a live reference or re-enter the receiver.
			Variant &a = p_stack[assign[1]];
			Variant &b = p_stack[next[5]];
			if (a.get_type() != Variant::INT || b.get_type() != Variant::INT ||
					p_stack[first].get_type() != Variant::NIL || p_stack[result].get_type() != Variant::NIL ||
					p_stack[next[2]].get_type() != Variant::NIL) {
				return 0;
			}
			GDScriptInstance *instance = receiver(p_object);
			if (!instance) {
				return 0;
			}
			// Cache only successful resolutions. Two names and the generation
			// identify the layout even if a call site or script is recycled.
			struct FieldPair {
				uint64_t generation;
				const void *first_name;
				const void *second_name;
				int left;
				int right;
			};
			static thread_local FieldPair pairs[32] = {};
			const uint64_t generation = instance->script->lookup_generation;
			const StringName &left_name = p_names[p_code[3]];
			const StringName &right_name = p_names[next[3]];
			const void *left_key = left_name.data_unique_pointer();
			const void *right_key = right_name.data_unique_pointer();
			FieldPair &pair = pairs[((uintptr_t(p_code) / sizeof(int)) ^ generation) & 31];
			if (unlikely(pair.generation != generation || pair.first_name != left_key || pair.second_name != right_key)) {
				const int left = lookup(instance, left_name);
				const int right = lookup(instance, right_name);
				if (left < 0 || right < 0 || instance->members[left].get_type() != Variant::INT || instance->members[right].get_type() != Variant::INT) {
					return 0;
				}
				pair = { generation, left_key, right_key, left, right };
			}
			// The live slot count and untyped values may still differ.
			const uint64_t count = instance->members.size();
			if (unlikely(uint64_t(pair.left) >= count || uint64_t(pair.right) >= count)) {
				return 0;
			}
			const Variant &left = instance->members[pair.left];
			const Variant &right = instance->members[pair.right];
			if (left.get_type() != Variant::INT || right.get_type() != Variant::INT) {
				return 0;
			}
			const uint64_t value = *VariantInternal::get_int(&left);
			*VariantInternal::get_int(&a) = int64_t(value + delta);
			*VariantInternal::get_int(&b) = *VariantInternal::get_int(&right);
			return int(next - p_code) + 10;
		}

		static _FORCE_INLINE_ bool transfer(Object *p_object, const StringName &p_name, Variant *p_value, bool p_write) {
			GDScriptInstance *instance = receiver(p_object);
			if (!instance) {
				return false;
			}
			const int slot = lookup(instance, p_name);
			if (slot < 0) {
				return false;
			}
			const Variant &field = instance->members[slot];
			const Variant::Type type = field.get_type();
			if (p_write) {
				if (p_value->get_type() != type) {
					return false; // Preserve conversion and error handling.
				}
				const Variant snapshot = *p_value;
				copy_validated_result(&instance->members.write[slot], &snapshot);
			} else if (p_value->get_type() == type) {
				copy_validated_result(p_value, &field);
			} else {
				// Replacing the destination can destroy the receiver or run
				// user code. Snapshot the field before releasing that value.
				*p_value = Variant(field);
			}
			return true;
		}
	};
#endif

	if (p_state) {
		// Use existing (supplied) state (awaited).
		stack = (Variant *)p_state->stack.ptr();
		instruction_args = (Variant **)&p_state->stack.ptr()[sizeof(Variant) * p_state->stack_size]; // `ptr()` to avoid bounds check.
		line = p_state->line;
		ip = p_state->ip;
		alloca_size = p_state->stack.size();
		script = p_state->script;
		p_instance = p_state->instance;
		defarg = p_state->defarg;

		// Responsibility for the stack is moved from `GDScriptFunctionState` to this method. So, we reset `p_state->stack_size`
		// to prevent `GDScriptFunctionState::_clear_stack()` from clearing the stack again.
		// NOTE: Strictly speaking, ownership doesn't move. However, we can be sure that `p_state->stack` won't be cleared
		// before the current call completes, and that `p_state` won't be resumed again.
		p_state->stack_size = 0;
	} else {
		if (p_argcount != _argument_count) {
			if (p_argcount > _argument_count) {
				if (!is_vararg()) {
					r_err.error = Callable::CallError::CALL_ERROR_TOO_MANY_ARGUMENTS;
					r_err.expected = _argument_count;
					call_depth--;
					return _get_default_variant_for_data_type(return_type);
				}
			} else if (p_argcount < _argument_count - _default_arg_count) {
				r_err.error = Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS;
				r_err.expected = _argument_count - _default_arg_count;
				call_depth--;
				return _get_default_variant_for_data_type(return_type);
			} else {
				defarg = _argument_count - p_argcount;
			}
		}

#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
		if (!unboxed_leaf.is_empty() && p_argcount == _argument_count) {
			Object *ref_owner = p_instance && p_instance->owner->is_ref_counted() ? p_instance->owner : nullptr;
			if (_try_call_unboxed(ref_owner, p_args, retvalue)) {
				call_depth--;
				return retvalue;
			}
		}
#endif

		alloca_size = sizeof(Variant *) * FIXED_ADDRESSES_MAX + sizeof(Variant *) * _instruction_args_size + sizeof(Variant) * _stack_size;

		uint8_t *aptr = (uint8_t *)alloca(alloca_size);
		stack = (Variant *)aptr;

		const int non_vararg_arg_count = MIN(p_argcount, _argument_count);
		for (int i = 0; i < non_vararg_arg_count; i++) {
			if (!argument_types[i].has_type()) {
				memnew_placement(&stack[i + FIXED_ADDRESSES_MAX], Variant(*p_args[i]));
				continue;
			}
			const GDScriptDataType &expected = argument_types[i];
			if (expected.kind == GDScriptDataType::BUILTIN && expected.builtin_type == p_args[i]->get_type()) {
				Variant *slot = &stack[i + FIXED_ADDRESSES_MAX];
				switch (expected.builtin_type) {
					case Variant::INT:
						initialize_value_argument<int64_t>(slot, p_args[i]);
						continue;
					case Variant::FLOAT:
						initialize_value_argument<double>(slot, p_args[i]);
						continue;
					case Variant::VECTOR2:
						initialize_value_argument<Vector2>(slot, p_args[i]);
						continue;
					case Variant::VECTOR3:
						initialize_value_argument<Vector3>(slot, p_args[i]);
						continue;
					default:
						break; // Containers may still require element type checks.
				}
			}
			// If types already match, don't call Variant::construct(). Constructors of some types
			// (e.g. packed arrays) do copies, whereas they pass by reference when inside a Variant.
			if (argument_types[i].is_type(*p_args[i], false)) {
				memnew_placement(&stack[i + FIXED_ADDRESSES_MAX], Variant(*p_args[i]));
				continue;
			}
			if (!argument_types[i].is_type(*p_args[i], true)) {
				r_err.error = Callable::CallError::CALL_ERROR_INVALID_ARGUMENT;
				r_err.argument = i;
				r_err.expected = argument_types[i].builtin_type;
				call_depth--;
				return _get_default_variant_for_data_type(return_type);
			}
			if (argument_types[i].kind == GDScriptDataType::BUILTIN) {
				if (argument_types[i].builtin_type == Variant::DICTIONARY && argument_types[i].has_container_element_types()) {
					const GDScriptDataType &arg_key_type = argument_types[i].get_container_element_type_or_variant(0);
					const GDScriptDataType &arg_value_type = argument_types[i].get_container_element_type_or_variant(1);
					Dictionary dict(p_args[i]->operator Dictionary(), arg_key_type.builtin_type, arg_key_type.native_type, arg_key_type.script_type, arg_value_type.builtin_type, arg_value_type.native_type, arg_value_type.script_type);
					memnew_placement(&stack[i + FIXED_ADDRESSES_MAX], Variant(dict));
				} else if (argument_types[i].builtin_type == Variant::ARRAY && argument_types[i].has_container_element_type(0)) {
					const GDScriptDataType &arg_type = argument_types[i].container_element_types[0];
					Array array(p_args[i]->operator Array(), arg_type.builtin_type, arg_type.native_type, arg_type.script_type);
					memnew_placement(&stack[i + FIXED_ADDRESSES_MAX], Variant(array));
				} else {
					Variant variant;
					Variant::construct(argument_types[i].builtin_type, variant, &p_args[i], 1, r_err);
					if (unlikely(r_err.error)) {
						r_err.error = Callable::CallError::CALL_ERROR_INVALID_ARGUMENT;
						r_err.argument = i;
						r_err.expected = argument_types[i].builtin_type;
						call_depth--;
						return _get_default_variant_for_data_type(return_type);
					}
					memnew_placement(&stack[i + FIXED_ADDRESSES_MAX], Variant(variant));
				}
			} else {
				memnew_placement(&stack[i + FIXED_ADDRESSES_MAX], Variant(*p_args[i]));
			}
		}
		for (int i = non_vararg_arg_count + FIXED_ADDRESSES_MAX; i < _stack_size; i++) {
			memnew_placement(&stack[i], Variant);
		}

		if (is_vararg()) {
			Array vararg;
			stack[_vararg_index] = vararg;
			if (p_argcount > _argument_count) {
				vararg.resize(p_argcount - _argument_count);
				for (int i = 0; i < p_argcount - _argument_count; i++) {
					vararg[i] = *p_args[i + _argument_count];
				}
			}
		}

		if (_instruction_args_size) {
			instruction_args = (Variant **)&aptr[sizeof(Variant) * _stack_size];
		} else {
			instruction_args = nullptr;
		}

		for (const Pair<int, Variant::Type> &E : temporary_slots) {
			type_init_function_table[E.second](&stack[E.first]);
		}
	}

	if (p_instance) {
		memnew_placement(&stack[ADDR_STACK_SELF], Variant(p_instance->owner));
		script = p_instance->script.ptr();
	} else {
		memnew_placement(&stack[ADDR_STACK_SELF], Variant);
		script = _script;
	}

	// We must call a `Variant` constructor here, as accessing an object without doing so is undefined behavior.
	memnew_placement(&stack[ADDR_STACK_CLASS], Variant);
	VariantInternal::object_assign_without_ref_unsafe(&stack[ADDR_STACK_CLASS], script);

	memnew_placement(&stack[ADDR_STACK_NIL], Variant);

	String err_text;

	GDScriptLanguage::CallLevel call_level;
	GDScriptLanguage::get_singleton()->enter_function(&call_level, p_instance, this, stack, &ip, &line);

#ifdef DEBUG_ENABLED
#define GD_ERR_BREAK(m_cond) \
	{ \
		if (unlikely(m_cond)) { \
			_err_print_error(FUNCTION_STR, __FILE__, __LINE__, "Condition ' " _STR(m_cond) " ' is true. Breaking..:"); \
			OPCODE_BREAK; \
		} \
	}

#define CHECK_SPACE(m_space) \
	GD_ERR_BREAK((ip + m_space) > _code_size)

#define GET_VARIANT_PTR(m_v, m_code_ofs) \
	Variant *m_v; \
	{ \
		int address = _code_ptr[ip + 1 + (m_code_ofs)]; \
		int address_type = (address & ADDR_TYPE_MASK) >> ADDR_BITS; \
		if (unlikely(address_type < 0 || address_type >= ADDR_TYPE_MAX)) { \
			err_text = "Bad address type."; \
			OPCODE_BREAK; \
		} \
		int address_index = address & ADDR_MASK; \
		if (unlikely(address_index < 0 || address_index >= variant_address_limits[address_type])) { \
			if (address_type == ADDR_TYPE_MEMBER && !p_instance) { \
				err_text = "Cannot access member without instance."; \
			} else { \
				err_text = "Bad address index."; \
			} \
			OPCODE_BREAK; \
		} \
		m_v = &variant_addresses[address_type][address_index]; \
		if (unlikely(!m_v)) \
			OPCODE_BREAK; \
	}

#else // !DEBUG_ENABLED
#define GD_ERR_BREAK(m_cond)
#define CHECK_SPACE(m_space)

#define GET_VARIANT_PTR(m_v, m_code_ofs) \
	Variant *m_v; \
	{ \
		int address = _code_ptr[ip + 1 + (m_code_ofs)]; \
		m_v = &variant_addresses[(address & ADDR_TYPE_MASK) >> ADDR_BITS][address & ADDR_MASK]; \
		if (unlikely(!m_v)) \
			OPCODE_BREAK; \
	}

#endif // DEBUG_ENABLED

#define LOAD_INSTRUCTION_ARGS \
	int instr_arg_count = _code_ptr[ip + 1]; \
	for (int i = 0; i < instr_arg_count; i++) { \
		GET_VARIANT_PTR(v, i + 1); \
		instruction_args[i] = v; \
	} \
	ip += 1; // Offset to skip instruction argcount.

#define GET_INSTRUCTION_ARG(m_v, m_idx) \
	Variant *m_v = instruction_args[m_idx]

#ifdef DEBUG_ENABLED
	uint64_t function_start_time = 0;
	uint64_t function_call_time = 0;

	if (GDScriptLanguage::get_singleton()->profiling) {
		function_start_time = OS::get_singleton()->get_ticks_usec();
		function_call_time = 0;
		profile.call_count.increment();
		profile.frame_call_count.increment();
	}
	bool exit_ok = false;
	int variant_address_limits[ADDR_TYPE_MAX] = { _stack_size, _constant_count, p_instance ? (int)p_instance->members.size() : 0 };
#endif

	bool awaited = false;
	Variant *variant_addresses[ADDR_TYPE_MAX] = { stack, _constants_ptr, p_instance ? p_instance->members.ptrw() : nullptr };

#ifdef DEBUG_ENABLED
	OPCODE_WHILE(ip < _code_size) {
		int last_opcode = _code_ptr[ip];
#else
	OPCODE_WHILE(true) {
#endif

		OPCODE_SWITCH(_code_ptr[ip]) {
			OPCODE(OPCODE_OPERATOR) {
				constexpr int _pointer_size = sizeof(Variant::ValidatedOperatorEvaluator) / sizeof(*_code_ptr);
				CHECK_SPACE(7 + _pointer_size);

				bool valid;
				Variant::Operator op = (Variant::Operator)_code_ptr[ip + 4];
				GD_ERR_BREAK(op >= Variant::OP_MAX);

				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);
				// Compute signatures (types of operands) so it can be optimized when matching.
				uint32_t op_signature = _code_ptr[ip + 5];
				uint32_t actual_signature = (a->get_type() << 8) | (b->get_type());

#ifdef DEBUG_ENABLED
				if (op == Variant::OP_DIVIDE || op == Variant::OP_MODULE) {
					// Don't optimize division and modulo since there's not check for division by zero with validated calls.
					op_signature = 0xFFFF;
					_code_ptr[ip + 5] = op_signature;
				}
#endif

				// Check if this is the first run. If so, store the current signature for the optimized path.
				if (unlikely(op_signature == 0)) {
					static Mutex initializer_mutex;
					initializer_mutex.lock();
					Variant::Type a_type = (Variant::Type)((actual_signature >> 8) & 0xFF);
					Variant::Type b_type = (Variant::Type)(actual_signature & 0xFF);

					Variant::ValidatedOperatorEvaluator op_func = Variant::get_validated_operator_evaluator(op, a_type, b_type);

					if (unlikely(!op_func)) {
#ifdef DEBUG_ENABLED
						err_text = "Invalid operands '" + Variant::get_type_name(a->get_type()) + "' and '" + Variant::get_type_name(b->get_type()) + "' in operator '" + Variant::get_operator_name(op) + "'.";
#endif
						initializer_mutex.unlock();
						OPCODE_BREAK;
					} else {
						Variant::Type ret_type = Variant::get_operator_return_type(op, a_type, b_type);
						VariantInternal::initialize(dst, ret_type);
						op_func(a, b, dst);

						// Check again in case another thread already set it.
						if (_code_ptr[ip + 5] == 0) {
							_code_ptr[ip + 5] = actual_signature;
							_code_ptr[ip + 6] = static_cast<int>(ret_type);
							Variant::ValidatedOperatorEvaluator *tmp = reinterpret_cast<Variant::ValidatedOperatorEvaluator *>(&_code_ptr[ip + 7]);
							*tmp = op_func;
						}
					}
					initializer_mutex.unlock();
				} else if (likely(op_signature == actual_signature)) {
#ifndef DEBUG_ENABLED
					// Only specialize exact, already cached signatures. Read operands
					// before changing a destination reused by a different result type.
					if (actual_signature == ((Variant::VECTOR3 << 8) | Variant::FLOAT) && op == Variant::OP_MULTIPLY) {
						const Vector3 result = *VariantInternal::get_vector3(a) * *VariantInternal::get_float(b);
						VariantTypeAdjust<Vector3>::adjust(dst);
						*VariantInternal::get_vector3(dst) = result;
						ip += 7 + _pointer_size;
						DISPATCH_OPCODE;
					}
					if (actual_signature == ((Variant::VECTOR3 << 8) | Variant::VECTOR3) && op == Variant::OP_ADD) {
						const Vector3 result = *VariantInternal::get_vector3(a) + *VariantInternal::get_vector3(b);
						VariantTypeAdjust<Vector3>::adjust(dst);
						*VariantInternal::get_vector3(dst) = result;
						ip += 7 + _pointer_size;
						DISPATCH_OPCODE;
					}
#endif
					// If the signature matches, we can use the optimized path.
					Variant::Type ret_type = static_cast<Variant::Type>(_code_ptr[ip + 6]);
					Variant::ValidatedOperatorEvaluator op_func = *reinterpret_cast<Variant::ValidatedOperatorEvaluator *>(&_code_ptr[ip + 7]);

					// Make sure the return value has the correct type.
					VariantInternal::initialize(dst, ret_type);
					op_func(a, b, dst);
				} else {
					// If the signature doesn't match, we have to use the slow path.
#ifdef DEBUG_ENABLED

					Variant ret;
					Variant::evaluate(op, *a, *b, ret, valid);
#else
					Variant::evaluate(op, *a, *b, *dst, valid);
#endif
#ifdef DEBUG_ENABLED
					if (!valid) {
						if (ret.get_type() == Variant::STRING) {
							//return a string when invalid with the error
							err_text = ret;
							err_text += " in operator '" + Variant::get_operator_name(op) + "'.";
						} else {
							err_text = "Invalid operands '" + Variant::get_type_name(a->get_type()) + "' and '" + Variant::get_type_name(b->get_type()) + "' in operator '" + Variant::get_operator_name(op) + "'.";
						}
						OPCODE_BREAK;
					}
					*dst = ret;
#endif
				}
				ip += 7 + _pointer_size;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_OPERATOR_VALIDATED) {
				CHECK_SPACE(5);

				int operator_idx = _code_ptr[ip + 4];
				GD_ERR_BREAK(operator_idx < 0 || operator_idx >= _operator_funcs_count);
				Variant::ValidatedOperatorEvaluator operator_func = _operator_funcs_ptr[operator_idx];

				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);

				operator_func(a, b, dst);

				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_OPERATOR_VALIDATED_ASSIGN) {
				CHECK_SPACE(8);

				int operator_idx = _code_ptr[ip + 4];
				GD_ERR_BREAK(operator_idx < 0 || operator_idx >= _operator_funcs_count);
				Variant::ValidatedOperatorEvaluator operator_func = _operator_funcs_ptr[operator_idx];

				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);

				operator_func(a, b, dst);

				ip += 5;
				GET_VARIANT_PTR(target, 0);
				copy_validated_result(target, dst);
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_NUMERIC_PAIR) {
				CHECK_SPACE(10);
				ip += execute_numeric_pair(variant_addresses, _code_ptr + ip);
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ADD_VECTOR3) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);

				*VariantInternal::get_vector3(dst) = *VariantInternal::get_vector3(a) + *VariantInternal::get_vector3(b);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SCALE_VECTOR3) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);

				*VariantInternal::get_vector3(dst) = *VariantInternal::get_vector3(a) * *VariantInternal::get_float(b);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_LEAF_RECURRENCE) {
				CHECK_SPACE(8);
				if (can_skip_loop_header(stack, _code_ptr + ip + 8) && _may_skip_loop_temporaries(stack) &&
						_try_leaf_recurrence(p_instance, variant_addresses, _code_ptr + ip, call_depth)) {
					ip = _code_ptr[ip + 7];
				} else {
					ip += 8;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_PUBLISH_POSITIONS) {
				CHECK_SPACE(5);
#if defined(GDSCRIPT_DIRECT_LEAF) && !defined(_3D_DISABLED)
				GET_VARIANT_PTR(count, 0);
				GET_VARIANT_PTR(targets, 1);
				GET_VARIANT_PTR(source, 2);
				int rejected = -1;
				if (can_skip_loop_header(stack, _code_ptr + ip + 5) && _may_skip_loop_temporaries(stack, source) &&
						count->get_type() == Variant::INT &&
						publish_node_positions(*targets, *source, *VariantInternal::get_int(count), segments.start, rejected)) {
					segments.start = 0;
					ip = _code_ptr[ip + 4];
				} else {
					ip += 5;
					ip += segments.fallback(stack, _code_ptr + ip, rejected);
				}
#else
				ip += 5;
#endif
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ARRAY_LOOP) {
				CHECK_SPACE(4);
				const int size = _code_ptr[ip + 2];
				const int words = 4 + 6 * size;
				CHECK_SPACE(words);
				GD_ERR_BREAK(size < 1 || size > ArrayStorage::MAX_STEPS);
				int rejected = -1;
#if defined(GDSCRIPT_DIRECT_LEAF) && !defined(_3D_DISABLED)
				const int start = segments.start;
				segments.start = 0;
#else
				const int start = 0;
#endif
				if (_try_array_program(p_instance, variant_addresses, _code_ptr + ip, call_depth, start, rejected)) {
					ip = _code_ptr[ip + 3];
				} else {
					ip += words;
#if defined(GDSCRIPT_DIRECT_LEAF) && !defined(_3D_DISABLED)
					segments.start = start;
					ip += segments.fallback(stack, _code_ptr + ip, rejected);
#endif
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_POSITION) {
				CHECK_SPACE(6);
				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(bound, 1);
				const int64_t next = ++(*VariantInternal::get_int(counter));
				if (next >= *VariantInternal::get_int(bound)) {
					ip = _code_ptr[ip + 4];
#if defined(GDSCRIPT_DIRECT_LEAF) && !defined(_3D_DISABLED)
				} else if (segments.retries > 0) {
					segments.retries--;
					segments.start = int(next);
					ip = _code_ptr[ip + 5]; // Re-read and validate every operand.
#endif
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_int(iterator) = next;
					ip += 6;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_UNBOXED_LOOP) {
				CHECK_SPACE(5);
				GET_VARIANT_PTR(count, 0);
				const int binding_count = _code_ptr[ip + 2];
				const int words = 5 + binding_count * UnboxedLoop::BINDING_WORDS + _code_ptr[ip + 3];
				CHECK_SPACE(words);
				const int64_t iterations = *VariantInternal::get_int(count);
				if (iterations > 0) {
					execute_unboxed_loop(variant_addresses, iterations, _code_ptr + ip + 5, binding_count, _code_ptr[ip + 4], _code_ptr + ip + words);
				}
				ip += words;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ADD_SCALED_VECTOR3) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(vector, 1);
				GET_VARIANT_PTR(scale, 2);

				// Form the rounded product before modifying a possibly aliased destination.
				const Vector3 scaled = *VariantInternal::get_vector3(vector) * *VariantInternal::get_float(scale);
				*VariantInternal::get_vector3(dst) += scaled;
				ip += 4;
			}
			DISPATCH_OPCODE;

			// Release-only specializations of the validated indexed handlers.
			// Out-of-range reads leave the destination untouched, as in Variant.
			OPCODE(OPCODE_GET_PACKED_VECTOR3) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(dst, 2);

				const PackedVector3Array &array = *VariantInternal::get_vector3_array(src);
				const int64_t size = array.size();
				int64_t offset = *VariantInternal::get_int(index);
				if (offset < 0) {
					offset += size;
				}
				if (likely(offset >= 0 && offset < size)) {
					const Vector3 element = array.ptr()[offset];
					VariantTypeAdjust<Vector3>::adjust(dst);
					*VariantInternal::get_vector3(dst) = element;
				}
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_PACKED_VECTOR3) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(value, 2);

				PackedVector3Array &array = *VariantInternal::get_vector3_array(dst);
				const int64_t size = array.size();
				int64_t offset = *VariantInternal::get_int(index);
				if (offset < 0) {
					offset += size;
				}
				if (likely(offset >= 0 && offset < size)) {
					// Request writable storage only after validating the index.
					array.ptrw()[offset] = *VariantInternal::get_vector3(value);
				}
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ADD_PACKED_VECTOR3) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(value, 2);

				PackedVector3Array &array = *VariantInternal::get_vector3_array(dst);
				const int64_t size = array.size();
				int64_t offset = *VariantInternal::get_int(index);
				if (offset < 0) {
					offset += size;
				}
				if (likely(offset >= 0 && offset < size)) {
					// Request writable storage only after validating the index.
					array.ptrw()[offset] += *VariantInternal::get_vector3(value);
				}
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_TYPE_TEST_BUILTIN) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				Variant::Type builtin_type = (Variant::Type)_code_ptr[ip + 3];
				GD_ERR_BREAK(builtin_type < 0 || builtin_type >= Variant::VARIANT_MAX);

				*dst = value->get_type() == builtin_type;
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_TYPE_TEST_ARRAY) {
				CHECK_SPACE(6);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				GET_VARIANT_PTR(script_type, 2);
				Variant::Type builtin_type = (Variant::Type)_code_ptr[ip + 4];
				int native_type_idx = _code_ptr[ip + 5];
				GD_ERR_BREAK(native_type_idx < 0 || native_type_idx >= _global_names_count);
				const StringName native_type = _global_names_ptr[native_type_idx];

				bool result = false;
				if (value->get_type() == Variant::ARRAY) {
					Array *array = VariantInternal::get_array(value);
					result = array->get_typed_builtin() == ((uint32_t)builtin_type) && array->get_typed_class_name() == native_type && array->get_typed_script() == *script_type;
				}

				*dst = result;
				ip += 6;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_TYPE_TEST_DICTIONARY) {
				CHECK_SPACE(9);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				GET_VARIANT_PTR(key_script_type, 2);
				Variant::Type key_builtin_type = (Variant::Type)_code_ptr[ip + 5];
				int key_native_type_idx = _code_ptr[ip + 6];
				GD_ERR_BREAK(key_native_type_idx < 0 || key_native_type_idx >= _global_names_count);
				const StringName key_native_type = _global_names_ptr[key_native_type_idx];

				GET_VARIANT_PTR(value_script_type, 3);
				Variant::Type value_builtin_type = (Variant::Type)_code_ptr[ip + 7];
				int value_native_type_idx = _code_ptr[ip + 8];
				GD_ERR_BREAK(value_native_type_idx < 0 || value_native_type_idx >= _global_names_count);
				const StringName value_native_type = _global_names_ptr[value_native_type_idx];

				bool result = false;
				if (value->get_type() == Variant::DICTIONARY) {
					Dictionary *dictionary = VariantInternal::get_dictionary(value);
					result = dictionary->get_typed_key_builtin() == ((uint32_t)key_builtin_type) && dictionary->get_typed_key_class_name() == key_native_type && dictionary->get_typed_key_script() == *key_script_type &&
							dictionary->get_typed_value_builtin() == ((uint32_t)value_builtin_type) && dictionary->get_typed_value_class_name() == value_native_type && dictionary->get_typed_value_script() == *value_script_type;
				}

				*dst = result;
				ip += 9;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_TYPE_TEST_NATIVE) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				int native_type_idx = _code_ptr[ip + 3];
				GD_ERR_BREAK(native_type_idx < 0 || native_type_idx >= _global_names_count);
				const StringName native_type = _global_names_ptr[native_type_idx];

				bool was_freed = false;
				Object *object = value->get_validated_object_with_check(was_freed);
				if (was_freed) {
					err_text = "Left operand of 'is' is a previously freed instance.";
					OPCODE_BREAK;
				}

				*dst = object && ClassDB::is_parent_class(object->get_class_name(), native_type);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_TYPE_TEST_SCRIPT) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				GET_VARIANT_PTR(type, 2);
				Script *script_type = Object::cast_to<Script>(type->operator Object *());
				GD_ERR_BREAK(!script_type);

				bool was_freed = false;
				Object *object = value->get_validated_object_with_check(was_freed);
				if (was_freed) {
					err_text = "Left operand of 'is' is a previously freed instance.";
					OPCODE_BREAK;
				}

				bool result = false;
				if (object && object->get_script_instance()) {
					Script *script_ptr = object->get_script_instance()->get_script().ptr();
					while (script_ptr) {
						if (script_ptr == script_type) {
							result = true;
							break;
						}
						script_ptr = script_ptr->get_base_script().ptr();
					}
				}

				*dst = result;
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_KEYED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(value, 2);

				bool valid;
#ifdef DEBUG_ENABLED
				Variant::VariantSetError err_code;
				dst->set(*index, *value, &valid, &err_code);
#else
				dst->set(*index, *value, &valid);
#endif
#ifdef DEBUG_ENABLED
				if (!valid) {
					if (dst->is_read_only()) {
						err_text = "Invalid assignment on read-only value (on base: '" + _get_var_type(dst) + "').";
					} else {
						Object *obj = dst->get_validated_object();
						String v = index->operator String();
						bool read_only_property = false;
						if (obj) {
							read_only_property = ClassDB::has_property(obj->get_class_name(), v) && (ClassDB::get_property_setter(obj->get_class_name(), v) == StringName());
						}
						if (read_only_property) {
							err_text = vformat(R"(Cannot set value into property "%s" (on base "%s") because it is read-only.)", v, _get_var_type(dst));
						} else {
							if (!v.is_empty()) {
								v = "'" + v + "'";
							} else {
								v = "of type '" + _get_var_type(index) + "'";
							}
							err_text = "Invalid assignment of property or key " + v + " with value of type '" + _get_var_type(value) + "' on a base object of type '" + _get_var_type(dst) + "'.";
							if (err_code == Variant::VariantSetError::SET_INDEXED_ERR) {
								err_text = "Invalid assignment of index " + v + " (on base: '" + _get_var_type(dst) + "') with value of type '" + _get_var_type(value) + "'.";
							}
						}
					}
					OPCODE_BREAK;
				}
#endif
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_KEYED_VALIDATED) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(value, 2);

				int index_setter = _code_ptr[ip + 4];
				GD_ERR_BREAK(index_setter < 0 || index_setter >= _keyed_setters_count);
				const Variant::ValidatedKeyedSetter setter = _keyed_setters_ptr[index_setter];

				bool valid;
				setter(dst, index, value, &valid);

#ifdef DEBUG_ENABLED
				if (!valid) {
					if (dst->is_read_only()) {
						err_text = "Invalid assignment on read-only value (on base: '" + _get_var_type(dst) + "').";
					} else {
						String v = index->operator String();
						if (!v.is_empty()) {
							v = "'" + v + "'";
						} else {
							v = "of type '" + _get_var_type(index) + "'";
						}
						err_text = "Invalid assignment of property or key " + v + " with value of type '" + _get_var_type(value) + "' on a base object of type '" + _get_var_type(dst) + "'.";
					}
					OPCODE_BREAK;
				}
#endif
				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_INDEXED_VALIDATED) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(value, 2);

				int index_setter = _code_ptr[ip + 4];
				GD_ERR_BREAK(index_setter < 0 || index_setter >= _indexed_setters_count);
				const Variant::ValidatedIndexedSetter setter = _indexed_setters_ptr[index_setter];

				int64_t int_index = *VariantInternal::get_int(index);

				bool oob;
				setter(dst, int_index, value, &oob);

#ifdef DEBUG_ENABLED
				if (oob) {
					if (dst->is_read_only()) {
						err_text = "Invalid assignment on read-only value (on base: '" + _get_var_type(dst) + "').";
					} else {
						String v = index->operator String();
						if (!v.is_empty()) {
							v = "'" + v + "'";
						} else {
							v = "of type '" + _get_var_type(index) + "'";
						}
						err_text = "Out of bounds set index " + v + " (on base: '" + _get_var_type(dst) + "')";
					}
					OPCODE_BREAK;
				}
#endif
				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_KEYED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(dst, 2);

				bool valid;
#ifdef DEBUG_ENABLED
				// Allow better error message in cases where src and dst are the same stack position.
				Variant::VariantGetError err_code;
				Variant ret = src->get(*index, &valid, &err_code);
#else
				*dst = src->get(*index, &valid);

#endif
#ifdef DEBUG_ENABLED
				if (!valid) {
					String v = index->operator String();
					if (!v.is_empty()) {
						v = "'" + v + "'";
					} else {
						v = "of type '" + _get_var_type(index) + "'";
					}
					err_text = "Invalid access to property or key " + v + " on a base object of type '" + _get_var_type(src) + "'.";
					if (err_code == Variant::VariantGetError::GET_INDEXED_ERR) {
						err_text = "Invalid access of index " + v + " on a base object of type: '" + _get_var_type(src) + "'.";
					}
					OPCODE_BREAK;
				}
				*dst = ret;
#endif
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_KEYED_VALIDATED) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(key, 1);
				GET_VARIANT_PTR(dst, 2);

				int index_getter = _code_ptr[ip + 4];
				GD_ERR_BREAK(index_getter < 0 || index_getter >= _keyed_getters_count);
				const Variant::ValidatedKeyedGetter getter = _keyed_getters_ptr[index_getter];

				bool valid;
#ifdef DEBUG_ENABLED
				// Allow better error message in cases where src and dst are the same stack position.
				Variant ret;
				getter(src, key, &ret, &valid);
#else
				getter(src, key, dst, &valid);
#endif
#ifdef DEBUG_ENABLED
				if (!valid) {
					String v = key->operator String();
					if (!v.is_empty()) {
						v = "'" + v + "'";
					} else {
						v = "of type '" + _get_var_type(key) + "'";
					}
					err_text = "Invalid access to property or key " + v + " on a base object of type '" + _get_var_type(src) + "'.";
					OPCODE_BREAK;
				}
				*dst = ret;
#endif
				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_INDEXED_VALIDATED) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(dst, 2);

				int index_getter = _code_ptr[ip + 4];
				GD_ERR_BREAK(index_getter < 0 || index_getter >= _indexed_getters_count);
				const Variant::ValidatedIndexedGetter getter = _indexed_getters_ptr[index_getter];

				int64_t int_index = *VariantInternal::get_int(index);

				bool oob;
				getter(src, int_index, dst, &oob);

#ifdef DEBUG_ENABLED
				if (oob) {
					String v = index->operator String();
					if (!v.is_empty()) {
						v = "'" + v + "'";
					} else {
						v = "of type '" + _get_var_type(index) + "'";
					}
					err_text = "Out of bounds get index " + v + " (on base: '" + _get_var_type(src) + "')";
					OPCODE_BREAK;
				}
#endif
				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_NAMED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				int indexname = _code_ptr[ip + 3];

				GD_ERR_BREAK(indexname < 0 || indexname >= _global_names_count);
				const StringName *index = &_global_names_ptr[indexname];
#ifdef GDSCRIPT_CALL_SITE_CACHE
				if (*index == CoreStringName(position) && value->get_type() == Variant::VECTOR2) {
					if (Object *object = dst->get_validated_object()) {
						if (Node2D *node = get_exact_node_2d(object)) {
							set_node_position(node, *index, *value);
						} else {
							bool accepted;
							object->set(*index, *value, &accepted);
						}
						ip += 4;
						DISPATCH_OPCODE;
					}
				}
#endif
#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED) && !defined(_3D_DISABLED)
				if (*index == CoreStringName(position) && value->get_type() == Variant::VECTOR3) {
					if (Object *object = dst->get_validated_object()) {
						if (Node3D *node = get_exact_node_3d(object)) {
							set_node_position(node, *index, *value);
						} else {
							// Reuse the validated object for the normal named access.
							bool accepted;
							object->set(*index, *value, &accepted);
						}
						ip += 4;
						DISPATCH_OPCODE;
					}
				}
#endif

#ifdef GDSCRIPT_CALL_SITE_CACHE
				if (dst->get_type() == Variant::OBJECT) {
					if (Object *object = dst->get_validated_object()) {
						if (!PlainField::transfer(object, *index, value, true)) {
							bool accepted;
							object->set(*index, *value, &accepted);
						}
						ip += 4;
						DISPATCH_OPCODE;
					}
				}
#endif
				bool valid;
				dst->set_named(*index, *value, valid);

#ifdef DEBUG_ENABLED
				if (!valid) {
					if (dst->is_read_only()) {
						err_text = "Invalid assignment on read-only value (on base: '" + _get_var_type(dst) + "').";
					} else {
						Object *obj = dst->get_validated_object();
						bool read_only_property = false;
						if (obj) {
							read_only_property = ClassDB::has_property(obj->get_class_name(), *index) && (ClassDB::get_property_setter(obj->get_class_name(), *index) == StringName());
						}
						if (read_only_property) {
							err_text = vformat(R"(Cannot set value into property "%s" (on base "%s") because it is read-only.)", String(*index), _get_var_type(dst));
						} else {
							err_text = "Invalid assignment of property or key '" + String(*index) + "' with value of type '" + _get_var_type(value) + "' on a base object of type '" + _get_var_type(dst) + "'.";
						}
					}
					OPCODE_BREAK;
				}
#endif
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_NAMED_VALIDATED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				int index_setter = _code_ptr[ip + 3];
				GD_ERR_BREAK(index_setter < 0 || index_setter >= _setters_count);
				const Variant::ValidatedSetter setter = _setters_ptr[index_setter];

				setter(dst, value);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_NAMED_VECTOR2) {
#ifdef GDSCRIPT_CALL_SITE_CACHE
				// The compiler proved three distinct stack slots. Never skip
				// destruction of a live temporary, a conversion or a callback.
				static_assert(ADDR_TYPE_STACK == 0);
				const int *site = _code_ptr + ip;
				const Variant &field_source = stack[site[1]];
				Variant &target = stack[site[5]];
				const StringName &field_name = _global_names_ptr[site[3]];
				if (field_source.get_type() == Variant::OBJECT && stack[site[2]].get_type() == Variant::NIL &&
						target.get_type() == Variant::VECTOR2) {
					Object *object = field_source.get_validated_object();
					GDScriptInstance *instance = object ? PlainField::receiver(object) : nullptr;
					if (instance) {
						const int slot = PlainField::lookup(instance, field_name);
						if (slot >= 0 && instance->members[slot].get_type() == Variant::VECTOR2) {
							*VariantInternal::get_vector2(&target) = *VariantInternal::get_vector2(&instance->members[slot]);
							ip += 10;
							DISPATCH_OPCODE;
						}
					}
				}
#endif
				goto named_fallback;
			}

			OPCODE(OPCODE_GET_NAMED_PAIR) {
#ifdef GDSCRIPT_CALL_SITE_CACHE
				GET_VARIANT_PTR(src, 0);
				if (src->get_type() == Variant::OBJECT && _global_names_ptr[_code_ptr[ip + 3]] != CoreStringName(position)) {
					if (Object *object = src->get_validated_object()) {
						const int words = PlainField::read_pair(object, _code_ptr + ip, _global_names_ptr, stack);
						if (words) {
							ip += words;
							DISPATCH_OPCODE;
						}
					}
				}
#endif
			}
#if !defined(__GNUC__) && !defined(__clang__)
			[[fallthrough]];
#endif
			OPCODE(OPCODE_GET_NAMED) {
			named_fallback:
				CHECK_SPACE(4);

				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);

				int indexname = _code_ptr[ip + 3];

				GD_ERR_BREAK(indexname < 0 || indexname >= _global_names_count);
				const StringName *index = &_global_names_ptr[indexname];
#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED) && (!defined(_3D_DISABLED) || defined(GDSCRIPT_CALL_SITE_CACHE))
				if (*index == CoreStringName(position)) {
					if (Object *object = src->get_validated_object()) {
						*dst = get_object_position(object, *index);
						ip += 4;
						DISPATCH_OPCODE;
					}
				}
#endif

#ifdef GDSCRIPT_CALL_SITE_CACHE
				if (src->get_type() == Variant::OBJECT) {
					if (Object *object = src->get_validated_object()) {
						if (!PlainField::transfer(object, *index, dst, false)) {
							bool accepted;
							*dst = object->get(*index, &accepted);
							// Consume an integer adjustment of this property without another
							// dispatch. Keep the setter separate: a getter may have changed
							// the receiver. Only overwrite an empty or integer result.
							constexpr int op_words = 7 + sizeof(Variant::ValidatedOperatorEvaluator) / sizeof(int);
							if (dst->get_type() == Variant::INT && _code_size - ip >= 4 + op_words && _code_ptr[ip + 4] == OPCODE_OPERATOR) {
								const int *op = _code_ptr + ip + 4;
								// Leave first-use initialization and mismatched signatures to the VM.
								if (op[5] == ((Variant::INT << 8) | Variant::INT) && op[1] == _code_ptr[ip + 2] &&
										(op[2] & ADDR_TYPE_MASK) == (ADDR_TYPE_CONSTANT << ADDR_BITS) &&
										!(op[3] & ADDR_TYPE_MASK) && (op[4] == Variant::OP_ADD || op[4] == Variant::OP_SUBTRACT)) {
									const Variant &rhs = _constants_ptr[op[2] & ADDR_MASK];
									Variant &result = stack[op[3]];
									if (rhs.get_type() == Variant::INT && (result.get_type() == Variant::NIL || result.get_type() == Variant::INT)) {
										const uint64_t a = *VariantInternal::get_int(dst);
										const uint64_t b = *VariantInternal::get_int(&rhs);
										VariantInternal::set_type(result, Variant::INT);
										*VariantInternal::get_int(&result) = int64_t(op[4] == Variant::OP_ADD ? a + b : a - b);
										ip += op_words;
									}
								}
							}
						}
						ip += 4;
						DISPATCH_OPCODE;
					}
				}
				// For a small record with an untyped key, copy a matching
				// scalar straight into a cleared temporary. A live destination
				// could run a destructor and mutate the dictionary.
				if (src->get_type() == Variant::DICTIONARY && dst->get_type() == Variant::NIL) {
					const Dictionary &record = *VariantInternal::get_dictionary(src);
					if (record.size() <= 2 && !record.is_typed_key()) {
						for (const KeyValue<Variant, Variant> &item : record) {
							if (item.value.get_type() == Variant::INT &&
									((item.key.get_type() == Variant::STRING_NAME && *VariantInternal::get_string_name(&item.key) == *index) ||
											(item.key.get_type() == Variant::STRING && *VariantInternal::get_string(&item.key) == *index))) {
								VariantInternal::set_type(*dst, Variant::INT);
								*VariantInternal::get_int(dst) = *VariantInternal::get_int(&item.value);
								break;
							}
						}
						if (dst->get_type() == Variant::INT) {
							ip += 4;
							DISPATCH_OPCODE;
						}
					}
				}
#endif
				bool valid;
#ifdef DEBUG_ENABLED
				//allow better error message in cases where src and dst are the same stack position
				Variant ret = src->get_named(*index, valid);

#else
				*dst = src->get_named(*index, valid);
#endif
#ifdef DEBUG_ENABLED
				if (!valid) {
					err_text = "Invalid access to property or key '" + index->operator String() + "' on a base object of type '" + _get_var_type(src) + "'.";
					OPCODE_BREAK;
				}
				*dst = ret;
#endif
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_NAMED_VALIDATED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);

				int index_getter = _code_ptr[ip + 3];
				GD_ERR_BREAK(index_getter < 0 || index_getter >= _getters_count);
				const Variant::ValidatedGetter getter = _getters_ptr[index_getter];

				getter(src, dst);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_MEMBER) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(src, 0);
				int indexname = _code_ptr[ip + 2];
				GD_ERR_BREAK(indexname < 0 || indexname >= _global_names_count);
				const StringName *index = &_global_names_ptr[indexname];
#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED) && !defined(_3D_DISABLED)
				if (*index == CoreStringName(position) && src->get_type() == Variant::VECTOR3) {
					if (Node3D *node = get_exact_node_3d(p_instance->owner)) {
						node->set_position(*VariantInternal::get_vector3(src));
						ip += 3;
						DISPATCH_OPCODE;
					}
				}
#endif

				bool valid;
#ifndef DEBUG_ENABLED
				ClassDB::set_property(p_instance->owner, *index, *src, &valid);
#else
				bool ok = ClassDB::set_property(p_instance->owner, *index, *src, &valid);
				if (!ok) {
					err_text = "Internal error setting property: " + String(*index);
					OPCODE_BREAK;
				} else if (!valid) {
					err_text = "Error setting property '" + String(*index) + "' with value of type " + Variant::get_type_name(src->get_type()) + ".";
					OPCODE_BREAK;
				}
#endif
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_MEMBER) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(dst, 0);
				int indexname = _code_ptr[ip + 2];
				GD_ERR_BREAK(indexname < 0 || indexname >= _global_names_count);
				const StringName *index = &_global_names_ptr[indexname];
#if !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED) && !defined(_3D_DISABLED)
				if (*index == CoreStringName(position)) {
					if (Node3D *node = get_exact_node_3d(p_instance->owner)) {
						*dst = node->get_position();
						ip += 3;
						DISPATCH_OPCODE;
					}
				}
#endif
#ifndef DEBUG_ENABLED
				ClassDB::get_property(p_instance->owner, *index, *dst);
#else
				bool ok = ClassDB::get_property(p_instance->owner, *index, *dst);
				if (!ok) {
					err_text = "Internal error getting property: " + String(*index);
					OPCODE_BREAK;
				}
#endif
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_STATIC_VARIABLE) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(value, 0);

				GET_VARIANT_PTR(_class, 1);
				GDScript *gdscript = Object::cast_to<GDScript>(_class->operator Object *());
				GD_ERR_BREAK(!gdscript);

				int index = _code_ptr[ip + 3];
				GD_ERR_BREAK(index < 0 || index >= gdscript->static_variables.size());

				gdscript->static_variables.write[index] = *value;

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_STATIC_VARIABLE) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(target, 0);

				GET_VARIANT_PTR(_class, 1);
				GDScript *gdscript = Object::cast_to<GDScript>(_class->operator Object *());
				GD_ERR_BREAK(!gdscript);

				int index = _code_ptr[ip + 3];
				GD_ERR_BREAK(index < 0 || index >= gdscript->static_variables.size());

				*target = gdscript->static_variables[index];

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

				*dst = *src;

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_NULL) {
				CHECK_SPACE(2);
				GET_VARIANT_PTR(dst, 0);

				// Release any previous value in place. Constructing and moving
				// a nil Variant here can add a call for every cleared slot.
				VariantInternal::clear(dst);

				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TRUE) {
				CHECK_SPACE(2);
				GET_VARIANT_PTR(dst, 0);

				*dst = true;

				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_FALSE) {
				CHECK_SPACE(2);
				GET_VARIANT_PTR(dst, 0);

				*dst = false;

				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TYPED_BUILTIN) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

				Variant::Type var_type = (Variant::Type)_code_ptr[ip + 3];
				GD_ERR_BREAK(var_type < 0 || var_type >= Variant::VARIANT_MAX);

				if (src->get_type() != var_type) {
#ifdef DEBUG_ENABLED
					if (Variant::can_convert_strict(src->get_type(), var_type)) {
#endif // DEBUG_ENABLED
						Callable::CallError ce;
						Variant::construct(var_type, *dst, const_cast<const Variant **>(&src), 1, ce);
					} else {
#ifdef DEBUG_ENABLED
						err_text = "Trying to assign value of type '" + Variant::get_type_name(src->get_type()) +
								"' to a variable of type '" + Variant::get_type_name(var_type) + "'.";
						OPCODE_BREAK;
					}
				} else {
#endif // DEBUG_ENABLED
					*dst = *src;
				}

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TYPED_ARRAY) {
				CHECK_SPACE(6);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

				GET_VARIANT_PTR(script_type, 2);
				Variant::Type builtin_type = (Variant::Type)_code_ptr[ip + 4];
				int native_type_idx = _code_ptr[ip + 5];
				GD_ERR_BREAK(native_type_idx < 0 || native_type_idx >= _global_names_count);
				const StringName native_type = _global_names_ptr[native_type_idx];

				if (src->get_type() != Variant::ARRAY) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to assign a value of type "%s" to a variable of type "Array[%s]".)",
							_get_var_type(src), _get_element_type(builtin_type, native_type, *script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				Array *array = VariantInternal::get_array(src);

				if (array->get_typed_builtin() != ((uint32_t)builtin_type) || array->get_typed_class_name() != native_type || array->get_typed_script() != *script_type) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to assign an array of type "%s" to a variable of type "Array[%s]".)",
							_get_var_type(src), _get_element_type(builtin_type, native_type, *script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				*dst = *src;

				ip += 6;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TYPED_DICTIONARY) {
				CHECK_SPACE(9);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

				GET_VARIANT_PTR(key_script_type, 2);
				Variant::Type key_builtin_type = (Variant::Type)_code_ptr[ip + 5];
				int key_native_type_idx = _code_ptr[ip + 6];
				GD_ERR_BREAK(key_native_type_idx < 0 || key_native_type_idx >= _global_names_count);
				const StringName key_native_type = _global_names_ptr[key_native_type_idx];

				GET_VARIANT_PTR(value_script_type, 3);
				Variant::Type value_builtin_type = (Variant::Type)_code_ptr[ip + 7];
				int value_native_type_idx = _code_ptr[ip + 8];
				GD_ERR_BREAK(value_native_type_idx < 0 || value_native_type_idx >= _global_names_count);
				const StringName value_native_type = _global_names_ptr[value_native_type_idx];

				if (src->get_type() != Variant::DICTIONARY) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to assign a value of type "%s" to a variable of type "Dictionary[%s, %s]".)",
							_get_var_type(src), _get_element_type(key_builtin_type, key_native_type, *key_script_type),
							_get_element_type(value_builtin_type, value_native_type, *value_script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				Dictionary *dictionary = VariantInternal::get_dictionary(src);

				if (dictionary->get_typed_key_builtin() != ((uint32_t)key_builtin_type) || dictionary->get_typed_key_class_name() != key_native_type || dictionary->get_typed_key_script() != *key_script_type ||
						dictionary->get_typed_value_builtin() != ((uint32_t)value_builtin_type) || dictionary->get_typed_value_class_name() != value_native_type || dictionary->get_typed_value_script() != *value_script_type) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to assign a dictionary of type "%s" to a variable of type "Dictionary[%s, %s]".)",
							_get_var_type(src), _get_element_type(key_builtin_type, key_native_type, *key_script_type),
							_get_element_type(value_builtin_type, value_native_type, *value_script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				*dst = *src;

				ip += 9;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TYPED_NATIVE) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

#ifdef DEBUG_ENABLED
				GET_VARIANT_PTR(type, 2);
				GDScriptNativeClass *nc = Object::cast_to<GDScriptNativeClass>(type->operator Object *());
				GD_ERR_BREAK(!nc);
				if (src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL) {
					err_text = "Trying to assign value of type '" + Variant::get_type_name(src->get_type()) +
							"' to a variable of type '" + nc->get_name() + "'.";
					OPCODE_BREAK;
				}

				if (src->get_type() == Variant::OBJECT) {
					bool was_freed = false;
					Object *src_obj = src->get_validated_object_with_check(was_freed);
					if (!src_obj && was_freed) {
						err_text = "Trying to assign invalid previously freed instance.";
						OPCODE_BREAK;
					}

					if (src_obj && !ClassDB::is_parent_class(src_obj->get_class_name(), nc->get_name())) {
						err_text = "Trying to assign value of type '" + src_obj->get_class_name() +
								"' to a variable of type '" + nc->get_name() + "'.";
						OPCODE_BREAK;
					}
				}
#endif // DEBUG_ENABLED
				*dst = *src;

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TYPED_SCRIPT) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

#ifdef DEBUG_ENABLED
				GET_VARIANT_PTR(type, 2);
				Script *base_type = Object::cast_to<Script>(type->operator Object *());

				GD_ERR_BREAK(!base_type);

				if (src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL) {
					err_text = "Trying to assign a non-object value to a variable of type '" + base_type->get_path().get_file() + "'.";
					OPCODE_BREAK;
				}

				if (src->get_type() == Variant::OBJECT) {
					bool was_freed = false;
					Object *val_obj = src->get_validated_object_with_check(was_freed);
					if (!val_obj && was_freed) {
						err_text = "Trying to assign invalid previously freed instance.";
						OPCODE_BREAK;
					}

					if (val_obj) { // src is not null
						ScriptInstance *scr_inst = val_obj->get_script_instance();
						if (!scr_inst) {
							err_text = "Trying to assign value of type '" + val_obj->get_class_name() +
									"' to a variable of type '" + base_type->get_path().get_file() + "'.";
							OPCODE_BREAK;
						}

						Script *src_type = scr_inst->get_script().ptr();
						bool valid = false;

						while (src_type) {
							if (src_type == base_type) {
								valid = true;
								break;
							}
							src_type = src_type->get_base_script().ptr();
						}

						if (!valid) {
							err_text = "Trying to assign value of type '" + val_obj->get_script_instance()->get_script()->get_path().get_file() +
									"' to a variable of type '" + base_type->get_path().get_file() + "'.";
							OPCODE_BREAK;
						}
					}
				}
#endif // DEBUG_ENABLED

				*dst = *src;

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CAST_TO_BUILTIN) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				Variant::Type to_type = (Variant::Type)_code_ptr[ip + 3];

				GD_ERR_BREAK(to_type < 0 || to_type >= Variant::VARIANT_MAX);

#ifdef DEBUG_ENABLED
				if (src->operator Object *() && !src->get_validated_object()) {
					err_text = "Trying to cast a freed object.";
					OPCODE_BREAK;
				}
#endif

				Callable::CallError err;
				Variant::construct(to_type, *dst, (const Variant **)&src, 1, err);

#ifdef DEBUG_ENABLED
				if (err.error != Callable::CallError::CALL_OK) {
					err_text = "Invalid cast: could not convert value to '" + Variant::get_type_name(to_type) + "'.";
					OPCODE_BREAK;
				}
#endif

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CAST_TO_NATIVE) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				GET_VARIANT_PTR(to_type, 2);

				GDScriptNativeClass *nc = Object::cast_to<GDScriptNativeClass>(to_type->operator Object *());
				GD_ERR_BREAK(!nc);

#ifdef DEBUG_ENABLED
				if (src->operator Object *() && !src->get_validated_object()) {
					err_text = "Trying to cast a freed object.";
					OPCODE_BREAK;
				}
				if (src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL) {
					err_text = "Invalid cast: can't convert a non-object value to an object type.";
					OPCODE_BREAK;
				}
#endif
				Object *src_obj = src->operator Object *();

				if (src_obj && !ClassDB::is_parent_class(src_obj->get_class_name(), nc->get_name())) {
					*dst = Variant(); // invalid cast, assign NULL
				} else {
					*dst = *src;
				}

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CAST_TO_SCRIPT) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				GET_VARIANT_PTR(to_type, 2);

				Script *base_type = Object::cast_to<Script>(to_type->operator Object *());

				GD_ERR_BREAK(!base_type);

#ifdef DEBUG_ENABLED
				if (src->operator Object *() && !src->get_validated_object()) {
					err_text = "Trying to cast a freed object.";
					OPCODE_BREAK;
				}
				if (src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL) {
					err_text = "Trying to assign a non-object value to a variable of type '" + base_type->get_path().get_file() + "'.";
					OPCODE_BREAK;
				}
#endif

				bool valid = false;

				if (src->get_type() != Variant::NIL && src->operator Object *() != nullptr) {
					ScriptInstance *scr_inst = src->operator Object *()->get_script_instance();

					if (scr_inst) {
						Script *src_type = src->operator Object *()->get_script_instance()->get_script().ptr();

						while (src_type) {
							if (src_type == base_type) {
								valid = true;
								break;
							}
							src_type = src_type->get_base_script().ptr();
						}
					}
				}

				if (valid) {
					*dst = *src; // Valid cast, copy the source object
				} else {
					*dst = Variant(); // invalid cast, assign NULL
				}

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(2 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];

				Variant::Type t = Variant::Type(_code_ptr[ip + 2]);

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				Callable::CallError err;
				Variant::construct(t, *dst, (const Variant **)argptrs, argc, err);

#ifdef DEBUG_ENABLED
				if (err.error != Callable::CallError::CALL_OK) {
					err_text = _get_call_error("'" + Variant::get_type_name(t) + "' constructor", (const Variant **)argptrs, argc, *dst, err);
					OPCODE_BREAK;
				}
#endif

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT_VALIDATED) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(2 + instr_arg_count);
				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];

				int constructor_idx = _code_ptr[ip + 2];
				GD_ERR_BREAK(constructor_idx < 0 || constructor_idx >= _constructors_count);
				Variant::ValidatedConstructor constructor = _constructors_ptr[constructor_idx];

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				constructor(dst, (const Variant **)argptrs);

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT_ARRAY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(1 + instr_arg_count);
				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				Array array;
				array.resize(argc);

				for (int i = 0; i < argc; i++) {
					array[i] = *(instruction_args[i]);
				}

				GET_INSTRUCTION_ARG(dst, argc);
				*dst = Variant(); // Clear potential previous typed array.

				*dst = array;

				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT_TYPED_ARRAY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);
				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];

				GET_INSTRUCTION_ARG(script_type, argc + 1);
				Variant::Type builtin_type = (Variant::Type)_code_ptr[ip + 2];
				int native_type_idx = _code_ptr[ip + 3];
				GD_ERR_BREAK(native_type_idx < 0 || native_type_idx >= _global_names_count);
				const StringName native_type = _global_names_ptr[native_type_idx];

				Array array;
				array.set_typed(builtin_type, native_type, *script_type);
				array.resize(argc);
				for (int i = 0; i < argc; i++) {
					// Use .set instead of operator[] to handle type conversion / validation.
					array.set(i, *(instruction_args[i]));
				}

				GET_INSTRUCTION_ARG(dst, argc);
				*dst = Variant(); // Clear potential previous typed array.

				*dst = array;

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT_DICTIONARY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(2 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				Dictionary dict;
				dict.reserve(argc);
				for (int i = 0; i < argc; i++) {
					GET_INSTRUCTION_ARG(k, i * 2 + 0);
					GET_INSTRUCTION_ARG(v, i * 2 + 1);
					dict[*k] = *v;
				}

				GET_INSTRUCTION_ARG(dst, argc * 2);

				*dst = Variant(); // Clear potential previous typed dictionary.

				*dst = dict;

				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT_TYPED_DICTIONARY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(6 + instr_arg_count);
				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];

				GET_INSTRUCTION_ARG(key_script_type, argc * 2 + 1);
				Variant::Type key_builtin_type = (Variant::Type)_code_ptr[ip + 2];
				int key_native_type_idx = _code_ptr[ip + 3];
				GD_ERR_BREAK(key_native_type_idx < 0 || key_native_type_idx >= _global_names_count);
				const StringName key_native_type = _global_names_ptr[key_native_type_idx];

				GET_INSTRUCTION_ARG(value_script_type, argc * 2 + 2);
				Variant::Type value_builtin_type = (Variant::Type)_code_ptr[ip + 4];
				int value_native_type_idx = _code_ptr[ip + 5];
				GD_ERR_BREAK(value_native_type_idx < 0 || value_native_type_idx >= _global_names_count);
				const StringName value_native_type = _global_names_ptr[value_native_type_idx];

				Dictionary dict;
				dict.set_typed(key_builtin_type, key_native_type, *key_script_type, value_builtin_type, value_native_type, *value_script_type);
				dict.reserve(argc);
				for (int i = 0; i < argc; i++) {
					GET_INSTRUCTION_ARG(k, i * 2 + 0);
					GET_INSTRUCTION_ARG(v, i * 2 + 1);
					// Use .set instead of operator[] to handle type conversion / validation.
					dict.set(*k, *v);
				}

				GET_INSTRUCTION_ARG(dst, argc * 2);

				*dst = Variant(); // Clear potential previous typed dictionary.

				*dst = dict;

				ip += 6;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_SELF_LEAF) {
#ifdef GDSCRIPT_DIRECT_LEAF
				// Resolve the live receiver and target. A subclass may override this
				// method, and script reload must not leave cached function pointers.
				if (p_instance && call_depth < MAX_CALL_DEPTH && stack[ADDR_STACK_SELF].get_type() == Variant::OBJECT) {
					Object *owner = *VariantInternal::get_object(&stack[ADDR_STACK_SELF]);
					// A native call may have replaced the script instance.
					if (can_call_leaf_directly(owner) && owner->get_script_instance() == p_instance &&
							p_instance->script.ptr() == _script && _script->valid) {
						const int count = _code_ptr[ip + 1];
						const int argc = count - 2;
						const StringName &method = _global_names_ptr[_code_ptr[ip + count + 3]];
						GDScriptFunction *const *target = _script->member_functions.getptr(method);
						GET_VARIANT_PTR(ret, count);
						if (target && !(*target)->unboxed_leaf.is_empty() && (*target)->_argument_count == argc &&
								(ret->get_type() == Variant::NIL || ret->get_type() == (*target)->return_type.builtin_type)) {
							for (int i = 0; i < argc; i++) {
								GET_VARIANT_PTR(arg, i + 1);
								instruction_args[i] = arg;
							}
							const bool completed = (*target)->inline_leaf != InlineLeaf::NONE
									? (*target)->_try_inline_leaf(instruction_args, *ret)
									: (*target)->_try_call_unboxed(nullptr, (const Variant **)instruction_args, *ret);
							if (completed) {
								ip += count + 4;
								DISPATCH_OPCODE;
							}
						}
					}
				}
#endif
				// Same operands as CALL_RETURN. On a miss, ip is unchanged.
#if !defined(__GNUC__) && !defined(__clang__)
				[[fallthrough]];
#endif
			}
			OPCODE(OPCODE_CALL_ASYNC)
			OPCODE(OPCODE_CALL_RETURN)
			OPCODE(OPCODE_CALL) {
				bool call_ret = (_code_ptr[ip]) != OPCODE_CALL;
#ifdef GDSCRIPT_CALL_SITE_CACHE
				const int *site = &_code_ptr[ip];
#endif
#ifdef DEBUG_ENABLED
				bool call_async = (_code_ptr[ip]) == OPCODE_CALL_ASYNC;
#endif
#ifdef GDSCRIPT_CALL_SITE_CACHE
				// Three arguments, receiver and result. Resolve these five
				// addresses directly only when every operand is on the stack.
				// Keep the ordinary argument array for validation and fallback.
				if (*site == OPCODE_CALL_RETURN && site[1] == 5 &&
						((site[2] | site[3] | site[4] | site[5] | site[6]) & ADDR_TYPE_MASK) == 0) {
					static_assert(ADDR_TYPE_STACK == 0);
					instruction_args[0] = &stack[site[2]];
					instruction_args[1] = &stack[site[3]];
					instruction_args[2] = &stack[site[4]];
					instruction_args[3] = &stack[site[5]];
					instruction_args[4] = &stack[site[6]];
					ip += 6;
				} else
#endif
				{
					LOAD_INSTRUCTION_ARGS
					CHECK_SPACE(3 + instr_arg_count);
					ip += instr_arg_count;
				}

				int argc = _code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				int methodname_idx = _code_ptr[ip + 2];
				GD_ERR_BREAK(methodname_idx < 0 || methodname_idx >= _global_names_count);
				const StringName *methodname = &_global_names_ptr[methodname_idx];

				GodotProfileZoneScriptSystemCall(methodname, source, name, *methodname, line);

				GET_INSTRUCTION_ARG(base, argc);
				Variant **argptrs = instruction_args;

#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;

				if (GDScriptLanguage::get_singleton()->profiling) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
				Variant::Type base_type = base->get_type();
				Object *base_obj = base->get_validated_object();
				StringName base_class = base_obj ? base_obj->get_class_name() : StringName();
#endif

				Variant temp_ret;
				Callable::CallError err;
				Variant *ret = call_ret ? instruction_args[argc + 1] : nullptr;
				bool dispatched = false;
#ifdef GDSCRIPT_CALL_SITE_CACHE
				// Cache resolution, never the receiver or its lifetime. Match
				// the ordinary Release Variant::callp object access.
				if ((*site == OPCODE_CALL || *site == OPCODE_CALL_RETURN) && base->get_type() == Variant::OBJECT) {
					Object *owner = *VariantInternal::get_object(base);
					ScriptInstance *si = owner ? owner->get_script_instance() : nullptr;
					// Do not ask an extension for its language or rely on it
					// to prove the concrete type. A query can run extension code.
					if (si && typeid(*si) == typeid(GDScriptInstance) &&
							(owner->is_ref_counted() ? &owner->get_gdtype() == &RefCounted::get_gdtype_static() : can_call_leaf_directly(owner))) {
						GDScriptInstance *instance = static_cast<GDScriptInstance *>(si);
						GDScript *script = instance->script.ptr();
						if (script && script->valid && script->lookup_generation) {
							struct CallSite {
								const int *site;
								const void *method;
								uint64_t generation;
								GDScriptFunction *target;
							};
							// Mixing the generation into the index lets different
							// classes share one bytecode site without constant eviction.
							static thread_local CallSite sites[64] = {};
							const uint64_t generation = script->lookup_generation;
							CallSite &entry = sites[((uintptr_t(site) / sizeof(int)) ^ generation) & 63];
							const void *key = methodname->data_unique_pointer();
							if (unlikely(entry.site != site || entry.generation != generation || entry.method != key)) {
								// free precedes script dispatch. _ready runs implicit
								// initializers. Inherited methods depend on other generations.
								GDScriptFunction *const *found = (*methodname == CoreStringName(free_) || *methodname == SceneStringName(_ready))
										? nullptr
										: script->member_functions.getptr(*methodname);
								entry = { site, key, generation, found ? *found : nullptr };
							}
							if (entry.target) {
								// Preserve argument validation, default arguments and
								// return lifetime. The call may replace the instance.
								err.error = Callable::CallError::CALL_OK;
								// Inline only a proven arithmetic leaf. A RefCounted
								// receiver still needs its observable self pin. Keep
								// the original temporary and write-back order on alias.
								GDScriptFunction *target = entry.target;
								const bool inlined = call_ret && target->inline_leaf != InlineLeaf::NONE &&
										argc == target->_argument_count && call_depth < MAX_CALL_DEPTH &&
										!owner->is_ref_counted() && target->_try_inline_leaf(argptrs, temp_ret);
								if (!inlined) {
									temp_ret = target->call(instance, (const Variant **)argptrs, argc, err);
								}
								dispatched = true;
							}
						}
					}
				}
#endif
				if (!dispatched) {
					base->callp(*methodname, (const Variant **)argptrs, argc, temp_ret, err);
				}
				if (call_ret) {
					*ret = temp_ret;
#ifdef DEBUG_ENABLED
					if (ret->get_type() == Variant::NIL) {
						if (base_type == Variant::OBJECT) {
							if (base_obj) {
								MethodBind *method = ClassDB::get_method(base_class, *methodname);
								if (*methodname == CoreStringName(free_) || (method && !method->has_return())) {
									err_text = R"(Trying to get a return value of a method that returns "void")";
									OPCODE_BREAK;
								}
							}
						} else if (Variant::has_builtin_method(base_type, *methodname) && !Variant::has_builtin_method_return_value(base_type, *methodname)) {
							err_text = R"(Trying to get a return value of a method that returns "void")";
							OPCODE_BREAK;
						}
					}

					if (!call_async && ret->get_type() == Variant::OBJECT) {
						// Check if getting a function state without await.
						bool was_freed = false;
						Object *obj = ret->get_validated_object_with_check(was_freed);

						if (obj && obj->is_class_ptr(GDScriptFunctionState::get_class_ptr_static())) {
							err_text = R"(Trying to call an async function without "await".)";
							OPCODE_BREAK;
						}
					}
#endif
				}
#ifdef DEBUG_ENABLED

				if (GDScriptLanguage::get_singleton()->profiling) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					if (GDScriptLanguage::get_singleton()->profile_native_calls && _profile_count_as_native(base_obj, *methodname)) {
						_profile_native_call(t_taken, *methodname, base_class);
					}
					function_call_time += t_taken;
				}

				if (err.error != Callable::CallError::CALL_OK) {
					String methodstr = *methodname;
					String basestr = _get_var_type(base);
					bool is_callable = false;

					if (methodstr == "call") {
						if (argc >= 1 && base->get_type() != Variant::CALLABLE) {
							methodstr = String(*argptrs[0]) + " (via call)";
							if (err.error == Callable::CallError::CALL_ERROR_INVALID_ARGUMENT) {
								err.argument += 1;
							}
						} else {
							methodstr = base->operator String() + " (Callable)";
							is_callable = true;
						}
					} else if (methodstr == "free") {
						if (err.error == Callable::CallError::CALL_ERROR_INVALID_METHOD) {
							if (base->is_ref_counted()) {
								err_text = "Attempted to free a RefCounted object.";
								OPCODE_BREAK;
							} else if (base->get_type() == Variant::OBJECT) {
								err_text = "Attempted to free a locked object (calling or emitting).";
								OPCODE_BREAK;
							}
						}
					} else if (methodstr == "call_recursive" && basestr == "TreeItem") {
						if (argc >= 1) {
							methodstr = String(*argptrs[0]) + " (via TreeItem.call_recursive)";
							if (err.error == Callable::CallError::CALL_ERROR_INVALID_ARGUMENT) {
								err.argument += 1;
							}
						}
					}

					if (is_callable) {
						err_text = _get_callable_call_error(vformat("function '%s'", methodstr), *base, (const Variant **)argptrs, argc, temp_ret, err);
					} else {
						err_text = _get_call_error(vformat("function '%s' in base '%s'", methodstr, basestr), (const Variant **)argptrs, argc, temp_ret, err);
					}
					OPCODE_BREAK;
				}
#endif // DEBUG_ENABLED

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_METHOD_BIND)
			OPCODE(OPCODE_CALL_METHOD_BIND_RET) {
				bool call_ret = (_code_ptr[ip]) == OPCODE_CALL_METHOD_BIND_RET;
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);
				GD_ERR_BREAK(_code_ptr[ip + 2] < 0 || _code_ptr[ip + 2] >= _methods_count);
				MethodBind *method = _methods_ptr[_code_ptr[ip + 2]];

				GodotProfileZoneScriptSystemCall(method, source, name, method->get_name(), line);

				GET_INSTRUCTION_ARG(base, argc);

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *base_obj = base->get_validated_object_with_check(freed);
				if (freed) {
					err_text = METHOD_CALL_ON_FREED_INSTANCE_ERROR(method);
					OPCODE_BREAK;
				} else if (!base_obj) {
					err_text = METHOD_CALL_ON_NULL_VALUE_ERROR(method);
					OPCODE_BREAK;
				}
#else
				Object *base_obj = base->operator Object *();
#endif
				Variant **argptrs = instruction_args;

#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				Variant temp_ret;
				Callable::CallError err;
				if (call_ret) {
					GET_INSTRUCTION_ARG(ret, argc + 1);
					temp_ret = method->call(base_obj, (const Variant **)argptrs, argc, err);
					*ret = temp_ret;
				} else {
					temp_ret = method->call(base_obj, (const Variant **)argptrs, argc, err);
				}

#ifdef DEBUG_ENABLED

				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}

				if (err.error != Callable::CallError::CALL_OK) {
					String methodstr = method->get_name();
					String basestr = _get_var_type(base);

					if (methodstr == "call") {
						if (argc >= 1) {
							methodstr = String(*argptrs[0]) + " (via call)";
							if (err.error == Callable::CallError::CALL_ERROR_INVALID_ARGUMENT) {
								err.argument += 1;
							}
						}
					} else if (methodstr == "free") {
						if (err.error == Callable::CallError::CALL_ERROR_INVALID_METHOD) {
							if (base->is_ref_counted()) {
								err_text = "Attempted to free a RefCounted object.";
								OPCODE_BREAK;
							} else if (base->get_type() == Variant::OBJECT) {
								err_text = "Attempted to free a locked object (calling or emitting).";
								OPCODE_BREAK;
							}
						}
					}
					err_text = _get_call_error("function '" + methodstr + "' in base '" + basestr + "'", (const Variant **)argptrs, argc, temp_ret, err);
					OPCODE_BREAK;
				}
#endif
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_BUILTIN_STATIC) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(4 + instr_arg_count);

				ip += instr_arg_count;

				GD_ERR_BREAK(_code_ptr[ip + 1] < 0 || _code_ptr[ip + 1] >= Variant::VARIANT_MAX);
				Variant::Type builtin_type = (Variant::Type)_code_ptr[ip + 1];

				int methodname_idx = _code_ptr[ip + 2];
				GD_ERR_BREAK(methodname_idx < 0 || methodname_idx >= _global_names_count);
				const StringName *methodname = &_global_names_ptr[methodname_idx];

				GodotProfileZoneScriptSystemCall(methodname, source, name, *methodname, line);

				int argc = _code_ptr[ip + 3];
				GD_ERR_BREAK(argc < 0);

				GET_INSTRUCTION_ARG(ret, argc);

				const Variant **argptrs = const_cast<const Variant **>(instruction_args);

				Callable::CallError err;
				Variant::call_static(builtin_type, *methodname, argptrs, argc, *ret, err);

#ifdef DEBUG_ENABLED
				if (err.error != Callable::CallError::CALL_OK) {
					err_text = _get_call_error("static function '" + methodname->operator String() + "' in type '" + Variant::get_type_name(builtin_type) + "'", argptrs, argc, *ret, err);
					OPCODE_BREAK;
				}
#endif

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_NATIVE_STATIC) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				GD_ERR_BREAK(_code_ptr[ip + 1] < 0 || _code_ptr[ip + 1] >= _methods_count);
				MethodBind *method = _methods_ptr[_code_ptr[ip + 1]];

				GodotProfileZoneScriptSystemCall(method, source, name, method->get_name(), line);

				int argc = _code_ptr[ip + 2];
				GD_ERR_BREAK(argc < 0);

				GET_INSTRUCTION_ARG(ret, argc);

				const Variant **argptrs = const_cast<const Variant **>(instruction_args);

#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				Callable::CallError err;
				*ret = method->call(nullptr, argptrs, argc, err);

#ifdef DEBUG_ENABLED
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}
#endif

				if (err.error != Callable::CallError::CALL_OK) {
					err_text = _get_call_error("static function '" + method->get_name().operator String() + "' in type '" + method->get_instance_class().operator String() + "'", argptrs, argc, *ret, err);
					OPCODE_BREAK;
				}

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_NATIVE_STATIC_VALIDATED_RETURN) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(_code_ptr[ip + 2] < 0 || _code_ptr[ip + 2] >= _methods_count);
				MethodBind *method = _methods_ptr[_code_ptr[ip + 2]];

				GodotProfileZoneScriptSystemCall(method, source, name, method->get_name(), line);

				Variant **argptrs = instruction_args;

#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				GET_INSTRUCTION_ARG(ret, argc);
				method->validated_call(nullptr, (const Variant **)argptrs, ret);

#ifdef DEBUG_ENABLED
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}
#endif

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_NATIVE_STATIC_VALIDATED_NO_RETURN) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(_code_ptr[ip + 2] < 0 || _code_ptr[ip + 2] >= _methods_count);
				MethodBind *method = _methods_ptr[_code_ptr[ip + 2]];

				GodotProfileZoneScriptSystemCall(method, source, name, method->get_name(), line);

				Variant **argptrs = instruction_args;
#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				GET_INSTRUCTION_ARG(ret, argc);
				VariantInternal::initialize(ret, Variant::NIL);
				method->validated_call(nullptr, (const Variant **)argptrs, nullptr);

#ifdef DEBUG_ENABLED
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}
#endif

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_METHOD_BIND_VALIDATED_RETURN) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(_code_ptr[ip + 2] < 0 || _code_ptr[ip + 2] >= _methods_count);
				MethodBind *method = _methods_ptr[_code_ptr[ip + 2]];

				GodotProfileZoneScriptSystemCall(method, source, name, method->get_name(), line);

				GET_INSTRUCTION_ARG(base, argc);

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *base_obj = base->get_validated_object_with_check(freed);
				if (freed) {
					err_text = METHOD_CALL_ON_FREED_INSTANCE_ERROR(method);
					OPCODE_BREAK;
				} else if (!base_obj) {
					err_text = METHOD_CALL_ON_NULL_VALUE_ERROR(method);
					OPCODE_BREAK;
				}
#else
				Object *base_obj = *VariantInternal::get_object(base);
#endif

				Variant **argptrs = instruction_args;

#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				GET_INSTRUCTION_ARG(ret, argc + 1);
				method->validated_call(base_obj, (const Variant **)argptrs, ret);

#ifdef DEBUG_ENABLED
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}
#endif

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_SET_POSITION_VALIDATED) {
#if defined(GDSCRIPT_DIRECT_LEAF) && !defined(_3D_DISABLED)
				CHECK_SPACE(7);
				GET_VARIANT_PTR(value, 1);
				GET_VARIANT_PTR(base, 2);
				GET_VARIANT_PTR(ret, 3);
				// A reused return slot may own an object. Let the original handler
				// clear it in the usual order before calling the native method.
				if (ret->get_type() == Variant::NIL && base->get_type() == Variant::OBJECT && value->get_type() == Variant::VECTOR3) {
					Node3D *node = VariantInternalAccessor<Node3D *>::get(base);
					node->set_position(*VariantInternal::get_vector3(value));
					ip += 7;
					DISPATCH_OPCODE;
				}
#endif
#if !defined(__GNUC__) && !defined(__clang__)
				[[fallthrough]];
#endif
			}
			OPCODE(OPCODE_CALL_METHOD_BIND_VALIDATED_NO_RETURN) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(_code_ptr[ip + 2] < 0 || _code_ptr[ip + 2] >= _methods_count);
				MethodBind *method = _methods_ptr[_code_ptr[ip + 2]];

				GodotProfileZoneScriptSystemCall(method, source, name, method->get_name(), line);

				GET_INSTRUCTION_ARG(base, argc);
#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *base_obj = base->get_validated_object_with_check(freed);
				if (freed) {
					err_text = METHOD_CALL_ON_FREED_INSTANCE_ERROR(method);
					OPCODE_BREAK;
				} else if (!base_obj) {
					err_text = METHOD_CALL_ON_NULL_VALUE_ERROR(method);
					OPCODE_BREAK;
				}
#else
				Object *base_obj = *VariantInternal::get_object(base);
#endif
				Variant **argptrs = instruction_args;
#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				GET_INSTRUCTION_ARG(ret, argc + 1);
				VariantInternal::initialize(ret, Variant::NIL);
				method->validated_call(base_obj, (const Variant **)argptrs, nullptr);

#ifdef DEBUG_ENABLED
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}
#endif

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_BUILTIN_TYPE_VALIDATED) {
				LOAD_INSTRUCTION_ARGS

				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GET_INSTRUCTION_ARG(base, argc);

				GD_ERR_BREAK(_code_ptr[ip + 2] < 0 || _code_ptr[ip + 2] >= _builtin_methods_count);
				Variant::ValidatedBuiltInMethod method = _builtin_methods_ptr[_code_ptr[ip + 2]];
				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(ret, argc + 1);
				method(base, (const Variant **)argptrs, argc, ret);

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_UTILITY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(_code_ptr[ip + 2] < 0 || _code_ptr[ip + 2] >= _global_names_count);
				StringName function = _global_names_ptr[_code_ptr[ip + 2]];

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				Callable::CallError err;
				Variant::call_utility_function(function, dst, (const Variant **)argptrs, argc, err);

#ifdef DEBUG_ENABLED
				if (err.error != Callable::CallError::CALL_OK) {
					String methodstr = function;
					if (dst->get_type() == Variant::STRING && !dst->operator String().is_empty()) {
						// Call provided error string.
						err_text = vformat(R"*(Error calling utility function "%s()": %s)*", methodstr, *dst);
					} else {
						err_text = _get_call_error(vformat(R"*(utility function "%s()")*", methodstr), (const Variant **)argptrs, argc, *dst, err);
					}
					OPCODE_BREAK;
				}
#endif
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_UTILITY_VALIDATED) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(_code_ptr[ip + 2] < 0 || _code_ptr[ip + 2] >= _utilities_count);
				Variant::ValidatedUtilityFunction function = _utilities_ptr[_code_ptr[ip + 2]];

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				function(dst, (const Variant **)argptrs, argc);

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_GDSCRIPT_UTILITY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(_code_ptr[ip + 2] < 0 || _code_ptr[ip + 2] >= _gds_utilities_count);
				GDScriptUtilityFunctions::FunctionPtr function = _gds_utilities_ptr[_code_ptr[ip + 2]];

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				Callable::CallError err;
				function(dst, (const Variant **)argptrs, argc, err);

#ifdef DEBUG_ENABLED
				if (err.error != Callable::CallError::CALL_OK) {
					String methodstr = gds_utilities_names[_code_ptr[ip + 2]];
					if (dst->get_type() == Variant::STRING && !dst->operator String().is_empty()) {
						// Call provided error string.
						err_text = vformat(R"*(Error calling GDScript utility function "%s()": %s)*", methodstr, *dst);
					} else {
						err_text = _get_call_error(vformat(R"*(GDScript utility function "%s()")*", methodstr), (const Variant **)argptrs, argc, *dst, err);
					}
					OPCODE_BREAK;
				}
#endif
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_SELF_BASE) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = _code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				int self_fun = _code_ptr[ip + 2];
#ifdef DEBUG_ENABLED
				if (self_fun < 0 || self_fun >= _global_names_count) {
					err_text = "compiler bug, function name not found";
					OPCODE_BREAK;
				}
#endif
				const StringName *methodname = &_global_names_ptr[self_fun];

				GodotProfileZoneScriptSystemCall(methodname, source, name, *methodname, line);

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				const GDScript *gds = _script;

				HashMap<StringName, GDScriptFunction *>::ConstIterator E;
				while (gds->base.ptr()) {
					gds = gds->base.ptr();
					E = gds->member_functions.find(*methodname);
					if (E) {
						break;
					}
				}

				Callable::CallError err;

				if (E) {
					*dst = E->value->call(p_instance, (const Variant **)argptrs, argc, err);
				} else if (gds->native.ptr()) {
					if (*methodname != GDScriptLanguage::get_singleton()->strings._init) {
						MethodBind *mb = ClassDB::get_method(gds->native->get_name(), *methodname);
						if (!mb) {
							err.error = Callable::CallError::CALL_ERROR_INVALID_METHOD;
						} else {
							*dst = mb->call(p_instance->owner, (const Variant **)argptrs, argc, err);
						}
					} else {
						err.error = Callable::CallError::CALL_OK;
					}
				} else {
					if (*methodname != GDScriptLanguage::get_singleton()->strings._init) {
						err.error = Callable::CallError::CALL_ERROR_INVALID_METHOD;
					} else {
						err.error = Callable::CallError::CALL_OK;
					}
				}

				if (err.error != Callable::CallError::CALL_OK) {
					String methodstr = *methodname;
					err_text = _get_call_error("function '" + methodstr + "'", (const Variant **)argptrs, argc, *dst, err);

					OPCODE_BREAK;
				}

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_AWAIT) {
				CHECK_SPACE(2);

				// Do the one-shot connect.
				GET_VARIANT_PTR(argobj, 0);

				Signal sig;
				bool is_signal = true;

				{
					Variant result = *argobj;

					if (argobj->get_type() == Variant::OBJECT) {
						bool was_freed = false;
						Object *obj = argobj->get_validated_object_with_check(was_freed);

						if (was_freed) {
							err_text = "Trying to await on a freed object.";
							OPCODE_BREAK;
						}

						// Is this even possible to be null at this point?
						if (obj) {
							if (obj->is_class_ptr(GDScriptFunctionState::get_class_ptr_static())) {
								result = Signal(obj, SNAME("completed"));
							}
						}
					}

					if (result.get_type() != Variant::SIGNAL) {
						// Not async, return immediately using the target from OPCODE_AWAIT_RESUME.
						GET_VARIANT_PTR(target, 2);
						*target = result;
						ip += 4; // Skip OPCODE_AWAIT_RESUME and its data.
						is_signal = false;
					} else {
						sig = result;
					}
				}

				if (is_signal) {
					Ref<GDScriptFunctionState> gdfs = memnew(GDScriptFunctionState);
					gdfs->function = this;

					gdfs->state.stack.resize(alloca_size);

					// First `FIXED_ADDRESSES_MAX` stack addresses are special, so we just skip them here.
					for (int i = FIXED_ADDRESSES_MAX; i < _stack_size; i++) {
						memnew_placement(&gdfs->state.stack.write[sizeof(Variant) * i], Variant(stack[i]));
					}
					gdfs->state.stack_size = _stack_size;
					gdfs->state.ip = ip + 2;
					gdfs->state.line = line;
					gdfs->state.script = _script;
					{
						MutexLock lock(GDScriptLanguage::get_singleton()->mutex);
						_script->pending_func_states.add(&gdfs->scripts_list);
						if (p_instance) {
							gdfs->state.instance = p_instance;
							p_instance->pending_func_states.add(&gdfs->instances_list);
						} else {
							gdfs->state.instance = nullptr;
						}
					}
#ifdef DEBUG_ENABLED
					gdfs->state.function_name = name;
					gdfs->state.script_path = _script->get_script_path();
#endif
					gdfs->state.defarg = defarg;
					gdfs->function = this;

					if (p_state) {
						// Pass down the signal from the first state.
						gdfs->state.completed = p_state->completed;
					} else {
						gdfs->state.completed = Signal(gdfs.ptr(), SNAME("completed"));
					}

					retvalue = gdfs;

					Error err = sig.connect(Callable(gdfs.ptr(), "_signal_callback").bind(retvalue), Object::CONNECT_ONE_SHOT);
					if (err != OK) {
						err_text = "Error connecting to signal: " + sig.get_name() + " during await.";
						OPCODE_BREAK;
					}

					awaited = true;

#ifdef DEBUG_ENABLED
					exit_ok = true;
#endif
					OPCODE_BREAK;
				}
			}
			DISPATCH_OPCODE; // Needed for synchronous calls (when result is immediately available).

			OPCODE(OPCODE_AWAIT_RESUME) {
				CHECK_SPACE(2);
#ifdef DEBUG_ENABLED
				if (!p_state) {
					err_text = ("Invalid Resume (bug?)");
					OPCODE_BREAK;
				}
#endif
				GET_VARIANT_PTR(result, 0);
				*result = p_state->result;
				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CREATE_LAMBDA) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(2 + instr_arg_count);

				ip += instr_arg_count;

				int captures_count = _code_ptr[ip + 1];
				GD_ERR_BREAK(captures_count < 0);

				int lambda_index = _code_ptr[ip + 2];
				GD_ERR_BREAK(lambda_index < 0 || lambda_index >= _lambdas_count);
				GDScriptFunction *lambda = _lambdas_ptr[lambda_index];

				Vector<Variant> captures;
				captures.resize(captures_count);
				for (int i = 0; i < captures_count; i++) {
					GET_INSTRUCTION_ARG(arg, i);
					captures.write[i] = *arg;
				}

				GDScriptLambdaCallable *callable = memnew(GDScriptLambdaCallable(Ref<GDScript>(script), lambda, captures));

				GET_INSTRUCTION_ARG(result, captures_count);
				*result = Callable(callable);

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CREATE_SELF_LAMBDA) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(2 + instr_arg_count);

				GD_ERR_BREAK(p_instance == nullptr);

				ip += instr_arg_count;

				int captures_count = _code_ptr[ip + 1];
				GD_ERR_BREAK(captures_count < 0);

				int lambda_index = _code_ptr[ip + 2];
				GD_ERR_BREAK(lambda_index < 0 || lambda_index >= _lambdas_count);
				GDScriptFunction *lambda = _lambdas_ptr[lambda_index];

				Vector<Variant> captures;
				captures.resize(captures_count);
				for (int i = 0; i < captures_count; i++) {
					GET_INSTRUCTION_ARG(arg, i);
					captures.write[i] = *arg;
				}

				GDScriptLambdaSelfCallable *callable;
				if (Object::cast_to<RefCounted>(p_instance->owner)) {
					callable = memnew(GDScriptLambdaSelfCallable(Ref<RefCounted>(Object::cast_to<RefCounted>(p_instance->owner)), lambda, captures));
				} else {
					callable = memnew(GDScriptLambdaSelfCallable(p_instance->owner, lambda, captures));
				}

				GET_INSTRUCTION_ARG(result, captures_count);
				*result = Callable(callable);

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_JUMP) {
				CHECK_SPACE(2);
				int to = _code_ptr[ip + 1];

				GD_ERR_BREAK(to < 0 || to > _code_size);
				ip = to;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_JUMP_IF) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(test, 0);

				bool result = test->booleanize();

				if (result) {
					int to = _code_ptr[ip + 2];
					GD_ERR_BREAK(to < 0 || to > _code_size);
					ip = to;
				} else {
					ip += 3;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_JUMP_IF_NOT) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(test, 0);

				bool result = test->booleanize();

				if (!result) {
					int to = _code_ptr[ip + 2];
					GD_ERR_BREAK(to < 0 || to > _code_size);
					ip = to;
				} else {
					ip += 3;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_JUMP_TO_DEF_ARGUMENT) {
				CHECK_SPACE(2);
				ip = _default_arg_ptr[defarg];
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_JUMP_IF_NOT_BORROWABLE) {
				CHECK_SPACE(4);
				bool borrow = false;
#ifdef GDSCRIPT_DIRECT_LEAF
				// A recycled slot may still own an object. Only elide writes to
				// empty slots: releasing an old value could change dispatch.
				GET_VARIANT_PTR(container, 0);
				GET_VARIANT_PTR(local, 1);
				if ((_code_ptr[ip + 1] & ADDR_TYPE_MASK) == (ADDR_TYPE_CONSTANT << ADDR_BITS)) {
					// A class constant requests the object proof. Child scripts are
					// compiled before the parent. An independently reloaded class
					// has a newer generation, even if its identity did not change.
					GDScript *child = Object::cast_to<GDScript>(container->get_validated_object());
					Object *owner = stack[ADDR_STACK_SELF].get_type() == Variant::OBJECT ? stack[ADDR_STACK_SELF].get_validated_object() : nullptr;
					if (owner && p_instance && owner->get_script_instance() == p_instance && p_instance->script.ptr() == _script &&
							local->get_type() == Variant::NIL && call_depth < MAX_CALL_DEPTH && _script->valid &&
							child && child->valid && child->_owner == _script && !child->get_script_instance() &&
							child->lookup_generation && child->lookup_generation < _script->lookup_generation) {
						GDScriptFunction *const *current = _script->member_functions.getptr(name);
						borrow = current && *current == this;
					}
				} else if (container->get_type() == Variant::NIL && local->get_type() == Variant::NIL &&
						p_instance && call_depth < MAX_CALL_DEPTH && stack[ADDR_STACK_SELF].get_type() == Variant::OBJECT) {
					Object *owner = stack[ADDR_STACK_SELF].get_validated_object();
					if (can_call_leaf_directly(owner) && owner->get_script_instance() == p_instance &&
							p_instance->script.ptr() == _script && _script->valid && _script->lookup_generation) {
						// Both definitions were analyzed together. Reject derived
						// receivers and callers suspended across a script reload.
						GDScriptFunction *const *current = _script->member_functions.getptr(name);
						borrow = current && *current == this;
					}
				}
#endif
				ip = borrow ? ip + 4 : _code_ptr[ip + 3];
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_JUMP_IF_SHARED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(val, 0);

				if (val->is_shared()) {
					int to = _code_ptr[ip + 2];
					GD_ERR_BREAK(to < 0 || to > _code_size);
					ip = to;
				} else {
					ip += 3;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_RETURN) {
				CHECK_SPACE(2);
				GET_VARIANT_PTR(r, 0);
				retvalue = *r;
#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_RETURN_TYPED_BUILTIN) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(r, 0);

				Variant::Type ret_type = (Variant::Type)_code_ptr[ip + 2];
				GD_ERR_BREAK(ret_type < 0 || ret_type >= Variant::VARIANT_MAX);

				if (r->get_type() != ret_type) {
					if (Variant::can_convert_strict(r->get_type(), ret_type)) {
						Callable::CallError ce;
						Variant::construct(ret_type, retvalue, const_cast<const Variant **>(&r), 1, ce);
					} else {
#ifdef DEBUG_ENABLED
						err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
								_get_var_type(r), Variant::get_type_name(ret_type));
#endif // DEBUG_ENABLED

						// Construct a base type anyway so type constraints are met.
						Callable::CallError ce;
						Variant::construct(ret_type, retvalue, nullptr, 0, ce);
						OPCODE_BREAK;
					}
				} else {
					retvalue = *r;
				}
#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif // DEBUG_ENABLED
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_RETURN_TYPED_ARRAY) {
				CHECK_SPACE(5);
				GET_VARIANT_PTR(r, 0);

				GET_VARIANT_PTR(script_type, 1);
				Variant::Type builtin_type = (Variant::Type)_code_ptr[ip + 3];
				int native_type_idx = _code_ptr[ip + 4];
				GD_ERR_BREAK(native_type_idx < 0 || native_type_idx >= _global_names_count);
				const StringName native_type = _global_names_ptr[native_type_idx];

				if (r->get_type() != Variant::ARRAY) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "Array[%s]".)",
							_get_var_type(r), Variant::get_type_name(builtin_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				Array *array = VariantInternal::get_array(r);

				if (array->get_typed_builtin() != ((uint32_t)builtin_type) || array->get_typed_class_name() != native_type || array->get_typed_script() != *script_type) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "Array[%s]".)",
							_get_var_type(r), _get_element_type(builtin_type, native_type, *script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				retvalue = *array;

#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif // DEBUG_ENABLED
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_RETURN_TYPED_DICTIONARY) {
				CHECK_SPACE(8);
				GET_VARIANT_PTR(r, 0);

				GET_VARIANT_PTR(key_script_type, 1);
				Variant::Type key_builtin_type = (Variant::Type)_code_ptr[ip + 4];
				int key_native_type_idx = _code_ptr[ip + 5];
				GD_ERR_BREAK(key_native_type_idx < 0 || key_native_type_idx >= _global_names_count);
				const StringName key_native_type = _global_names_ptr[key_native_type_idx];

				GET_VARIANT_PTR(value_script_type, 2);
				Variant::Type value_builtin_type = (Variant::Type)_code_ptr[ip + 6];
				int value_native_type_idx = _code_ptr[ip + 7];
				GD_ERR_BREAK(value_native_type_idx < 0 || value_native_type_idx >= _global_names_count);
				const StringName value_native_type = _global_names_ptr[value_native_type_idx];

				if (r->get_type() != Variant::DICTIONARY) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "Dictionary[%s, %s]".)",
							_get_var_type(r), _get_element_type(key_builtin_type, key_native_type, *key_script_type),
							_get_element_type(value_builtin_type, value_native_type, *value_script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				Dictionary *dictionary = VariantInternal::get_dictionary(r);

				if (dictionary->get_typed_key_builtin() != ((uint32_t)key_builtin_type) || dictionary->get_typed_key_class_name() != key_native_type || dictionary->get_typed_key_script() != *key_script_type ||
						dictionary->get_typed_value_builtin() != ((uint32_t)value_builtin_type) || dictionary->get_typed_value_class_name() != value_native_type || dictionary->get_typed_value_script() != *value_script_type) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "Dictionary[%s, %s]".)",
							_get_var_type(r), _get_element_type(key_builtin_type, key_native_type, *key_script_type),
							_get_element_type(value_builtin_type, value_native_type, *value_script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				retvalue = *dictionary;

#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif // DEBUG_ENABLED
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_RETURN_TYPED_NATIVE) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(r, 0);

				GET_VARIANT_PTR(type, 1);
				GDScriptNativeClass *nc = Object::cast_to<GDScriptNativeClass>(type->operator Object *());
				GD_ERR_BREAK(!nc);

				if (r->get_type() != Variant::OBJECT && r->get_type() != Variant::NIL) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
							_get_var_type(r), nc->get_name());
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *ret_obj = r->get_validated_object_with_check(freed);

				if (freed) {
					err_text = "Trying to return a previously freed instance.";
					OPCODE_BREAK;
				}
#else
				Object *ret_obj = r->operator Object *();
#endif // DEBUG_ENABLED
				if (ret_obj && !ClassDB::is_parent_class(ret_obj->get_class_name(), nc->get_name())) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
							_get_var_type(r), nc->get_name());
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}
				retvalue = *r;

#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif // DEBUG_ENABLED
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_RETURN_TYPED_SCRIPT) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(r, 0);

				GET_VARIANT_PTR(type, 1);
				Script *base_type = Object::cast_to<Script>(type->operator Object *());
				GD_ERR_BREAK(!base_type);

				if (r->get_type() != Variant::OBJECT && r->get_type() != Variant::NIL) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
							_get_var_type(r), GDScript::debug_get_script_name(Ref<Script>(base_type)));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *ret_obj = r->get_validated_object_with_check(freed);

				if (freed) {
					err_text = "Trying to return a previously freed instance.";
					OPCODE_BREAK;
				}
#else
				Object *ret_obj = r->operator Object *();
#endif // DEBUG_ENABLED

				if (ret_obj) {
					ScriptInstance *ret_inst = ret_obj->get_script_instance();
					if (!ret_inst) {
#ifdef DEBUG_ENABLED
						err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
								_get_var_type(r), GDScript::debug_get_script_name(Ref<GDScript>(base_type)));
#endif // DEBUG_ENABLED
						OPCODE_BREAK;
					}

					Script *ret_type = ret_obj->get_script_instance()->get_script().ptr();
					bool valid = false;

					while (ret_type) {
						if (ret_type == base_type) {
							valid = true;
							break;
						}
						ret_type = ret_type->get_base_script().ptr();
					}

					if (!valid) {
#ifdef DEBUG_ENABLED
						err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
								_get_var_type(r), GDScript::debug_get_script_name(Ref<GDScript>(base_type)));
#endif // DEBUG_ENABLED
						OPCODE_BREAK;
					}
				}
				retvalue = *r;

#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif // DEBUG_ENABLED
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_ITERATE_BEGIN) {
				CHECK_SPACE(8); // Space for this and a regular iterate.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				*counter = Variant();

				bool valid;
				if (!container->iter_init(*counter, valid)) {
#ifdef DEBUG_ENABLED
					if (!valid) {
						err_text = "Unable to iterate on object of type '" + Variant::get_type_name(container->get_type()) + "'.";
						OPCODE_BREAK;
					}
#endif
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);

					*iterator = container->iter_get(*counter, valid);
#ifdef DEBUG_ENABLED
					if (!valid) {
						err_text = "Unable to obtain iterator object of type '" + Variant::get_type_name(container->get_type()) + "'.";
						OPCODE_BREAK;
					}
#endif
					ip += 5; // Skip regular iterate which is always next.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_INT) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				int64_t size = *VariantInternal::get_int(container);

				VariantInternal::initialize(counter, Variant::INT);
				*VariantInternal::get_int(counter) = 0;

				if (size > 0) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::INT);
					*VariantInternal::get_int(iterator) = 0;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_FLOAT) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				double size = *VariantInternal::get_float(container);

				VariantInternal::initialize(counter, Variant::FLOAT);
				*VariantInternal::get_float(counter) = 0.0;

				if (size > 0) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::FLOAT);
					*VariantInternal::get_float(iterator) = 0;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_VECTOR2) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				Vector2 *bounds = VariantInternal::get_vector2(container);

				VariantInternal::initialize(counter, Variant::FLOAT);
				*VariantInternal::get_float(counter) = bounds->x;

				if (bounds->x < bounds->y) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::FLOAT);
					*VariantInternal::get_float(iterator) = bounds->x;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_VECTOR2I) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				Vector2i *bounds = VariantInternal::get_vector2i(container);

				VariantInternal::initialize(counter, Variant::FLOAT);
				*VariantInternal::get_int(counter) = bounds->x;

				if (bounds->x < bounds->y) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::INT);
					*VariantInternal::get_int(iterator) = bounds->x;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_VECTOR3) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				Vector3 *bounds = VariantInternal::get_vector3(container);
				double from = bounds->x;
				double to = bounds->y;
				double step = bounds->z;

				VariantInternal::initialize(counter, Variant::FLOAT);
				*VariantInternal::get_float(counter) = from;

				bool do_continue = from == to ? false : (from < to ? step > 0 : step < 0);

				if (do_continue) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::FLOAT);
					*VariantInternal::get_float(iterator) = from;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_VECTOR3I) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				Vector3i *bounds = VariantInternal::get_vector3i(container);
				int64_t from = bounds->x;
				int64_t to = bounds->y;
				int64_t step = bounds->z;

				VariantInternal::initialize(counter, Variant::INT);
				*VariantInternal::get_int(counter) = from;

				bool do_continue = from == to ? false : (from < to ? step > 0 : step < 0);

				if (do_continue) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::INT);
					*VariantInternal::get_int(iterator) = from;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_STRING) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				String *str = VariantInternal::get_string(container);

				VariantInternal::initialize(counter, Variant::INT);
				*VariantInternal::get_int(counter) = 0;

				if (!str->is_empty()) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::STRING);
					*VariantInternal::get_string(iterator) = str->substr(0, 1);

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_DICTIONARY) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				Dictionary *dict = VariantInternal::get_dictionary(container);
				const Variant *next = dict->next(nullptr);

				if (!dict->is_empty()) {
					GET_VARIANT_PTR(iterator, 2);
					*counter = *next;
					*iterator = *next;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_ARRAY) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				Array *array = VariantInternal::get_array(container);

				VariantInternal::initialize(counter, Variant::INT);
				*VariantInternal::get_int(counter) = 0;

				if (!array->is_empty()) {
					GET_VARIANT_PTR(iterator, 2);
					*iterator = ArrayStorage::read(*array, 0);

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

#define OPCODE_ITERATE_BEGIN_PACKED_ARRAY(m_var_type, m_elem_type, m_get_func, m_var_ret_type, m_ret_type, m_ret_get_func) \
	OPCODE(OPCODE_ITERATE_BEGIN_PACKED_##m_var_type##_ARRAY) { \
		CHECK_SPACE(8); \
		GET_VARIANT_PTR(counter, 0); \
		GET_VARIANT_PTR(container, 1); \
		Vector<m_elem_type> *array = VariantInternal::m_get_func(container); \
		VariantInternal::initialize(counter, Variant::INT); \
		*VariantInternal::get_int(counter) = 0; \
		if (!array->is_empty()) { \
			GET_VARIANT_PTR(iterator, 2); \
			VariantInternal::initialize(iterator, Variant::m_var_ret_type); \
			m_ret_type *it = VariantInternal::m_ret_get_func(iterator); \
			*it = array->get(0); \
			ip += 5; \
		} else { \
			int jumpto = _code_ptr[ip + 4]; \
			GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size); \
			ip = jumpto; \
		} \
	} \
	DISPATCH_OPCODE

			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(BYTE, uint8_t, get_byte_array, INT, int64_t, get_int);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(INT32, int32_t, get_int32_array, INT, int64_t, get_int);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(INT64, int64_t, get_int64_array, INT, int64_t, get_int);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(FLOAT32, float, get_float32_array, FLOAT, double, get_float);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(FLOAT64, double, get_float64_array, FLOAT, double, get_float);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(STRING, String, get_string_array, STRING, String, get_string);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(VECTOR2, Vector2, get_vector2_array, VECTOR2, Vector2, get_vector2);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(VECTOR3, Vector3, get_vector3_array, VECTOR3, Vector3, get_vector3);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(COLOR, Color, get_color_array, COLOR, Color, get_color);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(VECTOR4, Vector4, get_vector4_array, VECTOR4, Vector4, get_vector4);

			OPCODE(OPCODE_ITERATE_BEGIN_OBJECT) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *obj = container->get_validated_object_with_check(freed);
				if (freed) {
					err_text = "Trying to iterate on a previously freed object.";
					OPCODE_BREAK;
				} else if (!obj) {
					err_text = "Trying to iterate on a null value.";
					OPCODE_BREAK;
				}
#else
				Object *obj = *VariantInternal::get_object(container);
#endif

				*counter = Variant();
				Array ref = { *counter };
				Variant vref;
				VariantInternal::initialize(&vref, Variant::ARRAY);
				*VariantInternal::get_array(&vref) = ref;

				const Variant *args[] = { &vref };

				Callable::CallError ce;
				Variant has_next = obj->callp(CoreStringName(_iter_init), args, 1, ce);

#ifdef DEBUG_ENABLED
				if (ref.size() != 1 || ce.error != Callable::CallError::CALL_OK) {
					err_text = vformat(R"(There was an error calling "_iter_next" on iterator object of type %s.)", *container);
					OPCODE_BREAK;
				}
#endif
				if (!has_next.booleanize()) {
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					*counter = ref[0];

					GET_VARIANT_PTR(iterator, 2);
					*iterator = obj->callp(CoreStringName(_iter_get), (const Variant **)&counter, 1, ce);
#ifdef DEBUG_ENABLED
					if (ce.error != Callable::CallError::CALL_OK) {
						err_text = vformat(R"(There was an error calling "_iter_get" on iterator object of type %s.)", *container);
						OPCODE_BREAK;
					}
#endif

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_RANGE) {
				CHECK_SPACE(6);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(from_ptr, 1);
				GET_VARIANT_PTR(to_ptr, 2);
				GET_VARIANT_PTR(step_ptr, 3);

				int64_t from = *VariantInternal::get_int(from_ptr);
				int64_t to = *VariantInternal::get_int(to_ptr);
				int64_t step = *VariantInternal::get_int(step_ptr);

				VariantInternal::initialize(counter, Variant::INT);
				*VariantInternal::get_int(counter) = from;

				bool do_continue = from == to ? false : (from < to ? step > 0 : step < 0);

				if (do_continue) {
					GET_VARIANT_PTR(iterator, 4);
					VariantInternal::initialize(iterator, Variant::INT);
					*VariantInternal::get_int(iterator) = from;

					// Skip regular iterate.
					ip += 7;
				} else {
					// Jump to end of loop.
					int jumpto = _code_ptr[ip + 6];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				bool valid;
				if (!container->iter_next(*counter, valid)) {
#ifdef DEBUG_ENABLED
					if (!valid) {
						err_text = "Unable to iterate on object of type '" + Variant::get_type_name(container->get_type()) + "' (type changed since first iteration?).";
						OPCODE_BREAK;
					}
#endif
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);

					*iterator = container->iter_get(*counter, valid);
#ifdef DEBUG_ENABLED
					if (!valid) {
						err_text = "Unable to obtain iterator object of type '" + Variant::get_type_name(container->get_type()) + "' (but was obtained on first iteration?).";
						OPCODE_BREAK;
					}
#endif
					ip += 5; //loop again
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_INT) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				int64_t size = *VariantInternal::get_int(container);
				int64_t *count = VariantInternal::get_int(counter);

				(*count)++;

				if (*count >= size) {
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_int(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_FLOAT) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				double size = *VariantInternal::get_float(container);
				double *count = VariantInternal::get_float(counter);

				(*count)++;

				if (*count >= size) {
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_float(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_VECTOR2) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Vector2 *bounds = VariantInternal::get_vector2((const Variant *)container);
				double *count = VariantInternal::get_float(counter);

				(*count)++;

				if (*count >= bounds->y) {
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_float(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_VECTOR2I) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Vector2i *bounds = VariantInternal::get_vector2i((const Variant *)container);
				int64_t *count = VariantInternal::get_int(counter);

				(*count)++;

				if (*count >= bounds->y) {
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_int(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_VECTOR3) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Vector3 *bounds = VariantInternal::get_vector3((const Variant *)container);
				double *count = VariantInternal::get_float(counter);

				*count += bounds->z;

				if ((bounds->z < 0 && *count <= bounds->y) || (bounds->z > 0 && *count >= bounds->y)) {
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_float(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_VECTOR3I) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Vector3i *bounds = VariantInternal::get_vector3i((const Variant *)container);
				int64_t *count = VariantInternal::get_int(counter);

				*count += bounds->z;

				if ((bounds->z < 0 && *count <= bounds->y) || (bounds->z > 0 && *count >= bounds->y)) {
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_int(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_STRING) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const String *str = VariantInternal::get_string((const Variant *)container);
				int64_t *idx = VariantInternal::get_int(counter);
				(*idx)++;

				if (*idx >= str->length()) {
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_string(iterator) = str->substr(*idx, 1);

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_DICTIONARY) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Dictionary *dict = VariantInternal::get_dictionary((const Variant *)container);
				const Variant *next = dict->next(counter);

				if (!next) {
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*counter = *next;
					*iterator = *next;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_ARRAY) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Array *array = VariantInternal::get_array((const Variant *)container);
				int64_t *idx = VariantInternal::get_int(counter);
				(*idx)++;

				if (*idx >= array->size()) {
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*iterator = ArrayStorage::read(*array, *idx);

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

#define OPCODE_ITERATE_PACKED_ARRAY(m_var_type, m_elem_type, m_get_func, m_ret_get_func) \
	OPCODE(OPCODE_ITERATE_PACKED_##m_var_type##_ARRAY) { \
		CHECK_SPACE(4); \
		GET_VARIANT_PTR(counter, 0); \
		GET_VARIANT_PTR(container, 1); \
		const Vector<m_elem_type> *array = VariantInternal::m_get_func((const Variant *)container); \
		int64_t *idx = VariantInternal::get_int(counter); \
		(*idx)++; \
		if (*idx >= array->size()) { \
			int jumpto = _code_ptr[ip + 4]; \
			GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size); \
			ip = jumpto; \
		} else { \
			GET_VARIANT_PTR(iterator, 2); \
			*VariantInternal::m_ret_get_func(iterator) = array->get(*idx); \
			ip += 5; \
		} \
	} \
	DISPATCH_OPCODE

			OPCODE_ITERATE_PACKED_ARRAY(BYTE, uint8_t, get_byte_array, get_int);
			OPCODE_ITERATE_PACKED_ARRAY(INT32, int32_t, get_int32_array, get_int);
			OPCODE_ITERATE_PACKED_ARRAY(INT64, int64_t, get_int64_array, get_int);
			OPCODE_ITERATE_PACKED_ARRAY(FLOAT32, float, get_float32_array, get_float);
			OPCODE_ITERATE_PACKED_ARRAY(FLOAT64, double, get_float64_array, get_float);
			OPCODE_ITERATE_PACKED_ARRAY(STRING, String, get_string_array, get_string);
			OPCODE_ITERATE_PACKED_ARRAY(VECTOR2, Vector2, get_vector2_array, get_vector2);
			OPCODE_ITERATE_PACKED_ARRAY(VECTOR3, Vector3, get_vector3_array, get_vector3);
			OPCODE_ITERATE_PACKED_ARRAY(COLOR, Color, get_color_array, get_color);
			OPCODE_ITERATE_PACKED_ARRAY(VECTOR4, Vector4, get_vector4_array, get_vector4);

			OPCODE(OPCODE_ITERATE_OBJECT) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *obj = container->get_validated_object_with_check(freed);
				if (freed) {
					err_text = "Trying to iterate on a previously freed object.";
					OPCODE_BREAK;
				} else if (!obj) {
					err_text = "Trying to iterate on a null value.";
					OPCODE_BREAK;
				}
#else
				Object *obj = *VariantInternal::get_object(container);
#endif

				Array ref = { *counter };
				Variant vref;
				VariantInternal::initialize(&vref, Variant::ARRAY);
				*VariantInternal::get_array(&vref) = ref;

				const Variant *args[] = { &vref };

				Callable::CallError ce;
				Variant has_next = obj->callp(CoreStringName(_iter_next), args, 1, ce);

#ifdef DEBUG_ENABLED
				if (ref.size() != 1 || ce.error != Callable::CallError::CALL_OK) {
					err_text = vformat(R"(There was an error calling "_iter_next" on iterator object of type %s.)", *container);
					OPCODE_BREAK;
				}
#endif
				if (!has_next.booleanize()) {
					int jumpto = _code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					*counter = ref[0];

					GET_VARIANT_PTR(iterator, 2);
					*iterator = obj->callp(CoreStringName(_iter_get), (const Variant **)&counter, 1, ce);
#ifdef DEBUG_ENABLED
					if (ce.error != Callable::CallError::CALL_OK) {
						err_text = vformat(R"(There was an error calling "_iter_get" on iterator object of type %s.)", *container);
						OPCODE_BREAK;
					}
#endif

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_RANGE) {
				CHECK_SPACE(5);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(to_ptr, 1);
				GET_VARIANT_PTR(step_ptr, 2);

				int64_t to = *VariantInternal::get_int(to_ptr);
				int64_t step = *VariantInternal::get_int(step_ptr);

				int64_t *count = VariantInternal::get_int(counter);

				*count += step;

				if ((step < 0 && *count <= to) || (step > 0 && *count >= to)) {
					int jumpto = _code_ptr[ip + 5];
					GD_ERR_BREAK(jumpto < 0 || jumpto > _code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 3);
					*VariantInternal::get_int(iterator) = *count;

					ip += 6; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_STORE_GLOBAL) {
				CHECK_SPACE(3);
				int global_idx = _code_ptr[ip + 2];
				GD_ERR_BREAK(global_idx < 0 || global_idx >= GDScriptLanguage::get_singleton()->get_global_array_size());

				GET_VARIANT_PTR(dst, 0);
				*dst = GDScriptLanguage::get_singleton()->get_global_array()[global_idx];

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_STORE_NAMED_GLOBAL) {
				CHECK_SPACE(3);
				int globalname_idx = _code_ptr[ip + 2];
				GD_ERR_BREAK(globalname_idx < 0 || globalname_idx >= _global_names_count);
				const StringName *globalname = &_global_names_ptr[globalname_idx];
				if (unlikely(!GDScriptLanguage::get_singleton()->get_named_globals_map().has(*globalname))) {
					err_text = vformat(R"(Trying to access non-existent autoload singleton "%s".)", *globalname);
					OPCODE_BREAK;
				}

				GET_VARIANT_PTR(dst, 0);
				*dst = GDScriptLanguage::get_singleton()->get_named_globals_map()[*globalname];

				ip += 3;
			}
			DISPATCH_OPCODE;

#define OPCODE_TYPE_ADJUST(m_v_type, m_c_type) \
	OPCODE(OPCODE_TYPE_ADJUST_##m_v_type) { \
		CHECK_SPACE(2); \
		GET_VARIANT_PTR(arg, 0); \
		VariantTypeAdjust<m_c_type>::adjust(arg); \
		ip += 2; \
	} \
	DISPATCH_OPCODE

			OPCODE_TYPE_ADJUST(BOOL, bool);
			OPCODE_TYPE_ADJUST(INT, int64_t);
			OPCODE_TYPE_ADJUST(FLOAT, double);
			OPCODE_TYPE_ADJUST(STRING, String);
			OPCODE_TYPE_ADJUST(VECTOR2, Vector2);
			OPCODE_TYPE_ADJUST(VECTOR2I, Vector2i);
			OPCODE_TYPE_ADJUST(RECT2, Rect2);
			OPCODE_TYPE_ADJUST(RECT2I, Rect2i);
			OPCODE_TYPE_ADJUST(VECTOR3, Vector3);
			OPCODE_TYPE_ADJUST(VECTOR3I, Vector3i);
			OPCODE_TYPE_ADJUST(TRANSFORM2D, Transform2D);
			OPCODE_TYPE_ADJUST(VECTOR4, Vector4);
			OPCODE_TYPE_ADJUST(VECTOR4I, Vector4i);
			OPCODE_TYPE_ADJUST(PLANE, Plane);
			OPCODE_TYPE_ADJUST(QUATERNION, Quaternion);
			OPCODE_TYPE_ADJUST(AABB, AABB);
			OPCODE_TYPE_ADJUST(BASIS, Basis);
			OPCODE_TYPE_ADJUST(TRANSFORM3D, Transform3D);
			OPCODE_TYPE_ADJUST(PROJECTION, Projection);
			OPCODE_TYPE_ADJUST(COLOR, Color);
			OPCODE_TYPE_ADJUST(STRING_NAME, StringName);
			OPCODE_TYPE_ADJUST(NODE_PATH, NodePath);
			OPCODE_TYPE_ADJUST(RID, RID);
			OPCODE_TYPE_ADJUST(OBJECT, Object *);
			OPCODE_TYPE_ADJUST(CALLABLE, Callable);
			OPCODE_TYPE_ADJUST(SIGNAL, Signal);
			OPCODE_TYPE_ADJUST(DICTIONARY, Dictionary);
			OPCODE_TYPE_ADJUST(ARRAY, Array);
			OPCODE_TYPE_ADJUST(PACKED_BYTE_ARRAY, PackedByteArray);
			OPCODE_TYPE_ADJUST(PACKED_INT32_ARRAY, PackedInt32Array);
			OPCODE_TYPE_ADJUST(PACKED_INT64_ARRAY, PackedInt64Array);
			OPCODE_TYPE_ADJUST(PACKED_FLOAT32_ARRAY, PackedFloat32Array);
			OPCODE_TYPE_ADJUST(PACKED_FLOAT64_ARRAY, PackedFloat64Array);
			OPCODE_TYPE_ADJUST(PACKED_STRING_ARRAY, PackedStringArray);
			OPCODE_TYPE_ADJUST(PACKED_VECTOR2_ARRAY, PackedVector2Array);
			OPCODE_TYPE_ADJUST(PACKED_VECTOR3_ARRAY, PackedVector3Array);
			OPCODE_TYPE_ADJUST(PACKED_COLOR_ARRAY, PackedColorArray);
			OPCODE_TYPE_ADJUST(PACKED_VECTOR4_ARRAY, PackedVector4Array);

			OPCODE(OPCODE_ASSERT) {
				CHECK_SPACE(3);

#ifdef DEBUG_ENABLED
				GET_VARIANT_PTR(test, 0);
				bool result = test->booleanize();

				if (!result) {
					String message_str;
					if (_code_ptr[ip + 2] != 0) {
						GET_VARIANT_PTR(message, 1);
						Variant message_var = *message;
						if (message->get_type() != Variant::NIL) {
							message_str = message_var;
						}
					}
					if (message_str.is_empty()) {
						err_text = "Assertion failed.";
					} else {
						err_text = "Assertion failed: " + message_str;
					}
					OPCODE_BREAK;
				}

#endif
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_BREAKPOINT) {
#ifdef DEBUG_ENABLED
				if (EngineDebugger::is_active()) {
					GDScriptLanguage::get_singleton()->debug_break("Breakpoint Statement", true);
				}
#endif
				ip += 1;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_LINE) {
				CHECK_SPACE(2);

				line = _code_ptr[ip + 1];
				ip += 2;

				if (EngineDebugger::is_active()) {
					// line
					bool do_break = false;

					if (unlikely(EngineDebugger::get_script_debugger()->get_lines_left() > 0)) {
						if (EngineDebugger::get_script_debugger()->get_depth() <= 0) {
							EngineDebugger::get_script_debugger()->set_lines_left(EngineDebugger::get_script_debugger()->get_lines_left() - 1);
						}
						if (EngineDebugger::get_script_debugger()->get_lines_left() <= 0) {
							do_break = true;
						}
					}

					if (EngineDebugger::get_script_debugger()->is_breakpoint(line, source)) {
						do_break = true;
					}

					if (unlikely(do_break)) {
						GDScriptLanguage::get_singleton()->debug_break("Breakpoint", true);
					}

					EngineDebugger::get_singleton()->line_poll();
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_END) {
#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif
				OPCODE_BREAK;
			}

#if 0 // Enable for debugging.
			default: {
				err_text = "Illegal opcode " + itos(_code_ptr[ip]) + " at address " + itos(ip);
				OPCODE_BREAK;
			}
#endif
		}

		OPCODES_END
#ifdef DEBUG_ENABLED
		if (exit_ok) {
			OPCODE_OUT;
		}
		//error
		// function, file, line, error, explanation
		String err_file;
		bool instance_valid_with_script = p_instance && ObjectDB::get_instance(p_instance->owner_id) != nullptr && p_instance->script->is_valid();
		if (instance_valid_with_script && !get_script()->path.is_empty()) {
			err_file = get_script()->path;
		} else if (script) {
			err_file = script->path;
		}
		if (err_file.is_empty()) {
			err_file = "<built-in>";
		}
		String err_func = name;
		if (instance_valid_with_script && p_instance->script->local_name != StringName()) {
			err_func = p_instance->script->local_name.operator String() + "." + err_func;
		}
		int err_line = line;
		if (err_text.is_empty()) {
			err_text = "Internal script error! Opcode: " + itos(last_opcode) + " (please report).";
		}

		_err_print_error(err_func.utf8().get_data(), err_file.utf8().get_data(), err_line, err_text.utf8().get_data(), false, ERR_HANDLER_SCRIPT);
		GDScriptLanguage::get_singleton()->debug_break(err_text, false);

		// Get a default return type in case of failure
		retvalue = _get_default_variant_for_data_type(return_type);
#endif

		OPCODE_OUT;
	}

	OPCODES_OUT
#ifdef DEBUG_ENABLED
	if (GDScriptLanguage::get_singleton()->profiling) {
		uint64_t time_taken = OS::get_singleton()->get_ticks_usec() - function_start_time;
		profile.total_time.add(time_taken);
		profile.self_time.add(time_taken - function_call_time);
		profile.frame_total_time.add(time_taken);
		profile.frame_self_time.add(time_taken - function_call_time);
		if (Thread::get_caller_id() == Thread::get_main_id()) {
			GDScriptLanguage::get_singleton()->script_frame_time += time_taken - function_call_time;
		}
	}
#endif

	if (p_state && !awaited) {
		// This means we have finished executing a resumed function and it was not awaited again.
		// Exit function only after executing the remaining function states to preserve async call stack.
		// Postpone the function exiting and the call stack clearing until the last `await` is completed.
		// This ensures the call stack can be properly shown when using `await`, showing what resumed the function.

		// Signal the next function-state to resume.
		const Variant *args[1] = { &retvalue };
		p_state->completed.emit(args, 1);
	}

	GDScriptLanguage::get_singleton()->exit_function();

	// We deliberately avoid calling the destructor for `ADDR_STACK_CLASS`, since we initialized it
	// without incrementing any reference count that it might have.
	stack[ADDR_STACK_SELF].~Variant();
	stack[ADDR_STACK_NIL].~Variant();

	for (int i = FIXED_ADDRESSES_MAX; i < _stack_size; i++) {
		stack[i].~Variant();
	}

	call_depth--;

	return retvalue;
}

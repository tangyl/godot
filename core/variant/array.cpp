/**************************************************************************/
/*  array.cpp                                                             */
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

#include "array.h"
#include "array_storage.h"

STATIC_ASSERT_INCOMPLETE_TYPE(class, Dictionary);
STATIC_ASSERT_INCOMPLETE_TYPE(class, Object);
STATIC_ASSERT_INCOMPLETE_TYPE(class, String);

#include "core/math/math_funcs.h"
#include "core/object/script_language.h"
#include "core/templates/hashfuncs.h"
#include "core/templates/vector.h"
#include "core/variant/callable.h"
#include "core/variant/container_type_validate.h"
#include "core/variant/dictionary.h"
#include "modules/modules_enabled.gen.h"

#include <atomic>

struct ArrayPrivate {
	SafeRefCount refcount;
	union {
		Vector<Variant> array;
		Vector<int64_t> integers;
		Vector<double> floats;
		Vector<Vector2> vectors2;
		Vector<Vector3> vectors3;
	};
	Variant *read_only = nullptr;
	ContainerTypeValidate typed;

	// Keep the original fields in place for Mono. Null selects compact
	// storage. A const API can publish a boxed copy concurrently with
	// value reads. Keep the old buffer alive for those readers until
	// clear or destruction. Mutations still require external exclusion.
	std::atomic<Vector<Variant> *> values{ &array };

	ArrayPrivate() :
			array() {}
	ArrayPrivate(std::initializer_list<Variant> p_init) :
			array(p_init) {}

	_FORCE_INLINE_ bool is_native() const {
		return values.load(std::memory_order_acquire) == nullptr;
	}

	template <typename F>
	_FORCE_INLINE_ decltype(auto) visit(F p_function) {
		switch (typed.variant_type) {
			case Variant::INT:
				return p_function(integers);
			case Variant::FLOAT:
				return p_function(floats);
			case Variant::VECTOR2:
				return p_function(vectors2);
			default:
				DEV_ASSERT(typed.variant_type == Variant::VECTOR3);
				return p_function(vectors3);
		}
	}

	void enable_native() {
#if !defined(MODULE_MONO_ENABLED) && !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED)
		// Mono accesses Vector<Variant> directly. Leave those builds boxed.
		if (typed.variant_type == Variant::INT || typed.variant_type == Variant::FLOAT ||
				typed.variant_type == Variant::VECTOR2 || typed.variant_type == Variant::VECTOR3) {
			DEV_ASSERT(array.is_empty());
			array.~Vector();
			switch (typed.variant_type) {
				case Variant::INT:
					memnew_placement(&integers, Vector<int64_t>);
					break;
				case Variant::FLOAT:
					memnew_placement(&floats, Vector<double>);
					break;
				case Variant::VECTOR2:
					memnew_placement(&vectors2, Vector<Vector2>);
					break;
				default:
					memnew_placement(&vectors3, Vector<Vector3>);
					break;
			}
			values.store(nullptr, std::memory_order_release);
		}
#endif
	}

	_NO_INLINE_ Vector<Variant> *promote() {
		Vector<Variant> *copy = memnew(Vector<Variant>);
		visit([&](const auto &p_buffer) {
			const int count = p_buffer.size();
			CRASH_COND(copy->resize(count) != OK);
			Variant *dst = copy->ptrw();
			for (int i = 0; i < count; i++) {
				dst[i] = p_buffer[i];
			}
		});
		Vector<Variant> *expected = nullptr;
		if (!values.compare_exchange_strong(expected, copy, std::memory_order_acq_rel)) {
			memdelete(copy);
			return expected;
		}
		return copy;
	}

	_FORCE_INLINE_ Vector<Variant> &boxed() {
		Vector<Variant> *current = values.load(std::memory_order_acquire);
		return current ? *current : *promote();
	}

	bool copy_native(ArrayPrivate *p_from) {
		if (!is_native() || !p_from->is_native()) {
			return false;
		}
		DEV_ASSERT(typed.variant_type == p_from->typed.variant_type);
		switch (typed.variant_type) {
			case Variant::INT:
				integers = p_from->integers;
				break;
			case Variant::FLOAT:
				floats = p_from->floats;
				break;
			case Variant::VECTOR2:
				vectors2 = p_from->vectors2;
				break;
			default:
				vectors3 = p_from->vectors3;
				break;
		}
		return true;
	}

	~ArrayPrivate() {
		Vector<Variant> *current = values.load(std::memory_order_relaxed);
		if (current == &array) {
			array.~Vector();
		} else {
			if (current) {
				memdelete(current);
			}
			visit([](auto &p_buffer) { p_buffer.~Vector(); });
		}
	}
};

static _FORCE_INLINE_ ArrayPrivate *get_storage(const Array &p_array) {
	return static_cast<ArrayPrivate *>(const_cast<void *>(p_array.id()));
}

static _FORCE_INLINE_ bool adjust_array_index(int64_t &r_index, int64_t p_size) {
	if (r_index < 0) {
		r_index += p_size;
	}
	return r_index < 0 || r_index >= p_size;
}

// Hold the Vector objects, not their element pointers. ptrw() may detach
// shared storage, so every kernel resolves its source after detachment.
struct ArrayLoopBuffers {
	void *src;
	void *dst;
};

static void *resolve_array_buffer(Variant &p_value, int p_element, int64_t p_count, bool p_write) {
	auto checked = [&](auto &p_buffer, Variant::Type p_type) -> void * {
		return int(p_type) == p_element && p_buffer.size() >= p_count ? &p_buffer : nullptr;
	};
	switch (p_value.get_type()) {
		case Variant::ARRAY: {
			ArrayPrivate *data = get_storage(VariantInternalAccessor<Array>::get(&p_value));
			if (!data->is_native() || (p_write && data->read_only)) {
				return nullptr;
			}
			return data->visit([&](auto &p_buffer) { return checked(p_buffer, data->typed.variant_type); });
		}
		case Variant::PACKED_INT64_ARRAY:
			return checked(*VariantInternal::get_int64_array(&p_value), Variant::INT);
		case Variant::PACKED_FLOAT64_ARRAY:
			return checked(*VariantInternal::get_float64_array(&p_value), Variant::FLOAT);
		case Variant::PACKED_VECTOR2_ARRAY:
			return checked(*VariantInternal::get_vector2_array(&p_value), Variant::VECTOR2);
		case Variant::PACKED_VECTOR3_ARRAY:
			return checked(*VariantInternal::get_vector3_array(&p_value), Variant::VECTOR3);
		default:
			return nullptr;
	}
}

bool ArrayStorage::prepare_vector3_updates(const Step *p_steps, int p_size, int64_t p_count, Vector3Update *r_updates) {
	if (p_size < 1 || p_size > 2 || p_count <= 0) {
		return false;
	}
	Vector<Vector3> *dst[2];
	const Vector<Vector3> *src[2];
	for (int i = 0; i < p_size; i++) {
		const Step &step = p_steps[i];
		if (step.op != Loop::ADD_SCALED || step.element != Variant::VECTOR3 || step.scale->get_type() != Variant::FLOAT) {
			return false;
		}
		dst[i] = static_cast<Vector<Vector3> *>(resolve_array_buffer(*step.dst, Variant::VECTOR3, p_count, true));
		src[i] = static_cast<const Vector<Vector3> *>(resolve_array_buffer(*step.src, Variant::VECTOR3, p_count, false));
		if (!dst[i] || !src[i]) {
			return false;
		}
		r_updates[i].scale = *VariantInternal::get_float(step.scale);
	}
	// Resolve all writes before reading any pointer. The second step may
	// read a vector detached by the first (or vice versa).
	for (int i = 0; i < p_size; i++) {
		r_updates[i].dst = dst[i]->ptrw();
	}
	for (int i = 0; i < p_size; i++) {
		r_updates[i].src = src[i]->ptr();
	}
	return true;
}

const Vector3 *ArrayStorage::borrow_vector3_data(Variant &p_array, int64_t p_count) {
	const auto *buffer = static_cast<const Vector<Vector3> *>(resolve_array_buffer(p_array, Variant::VECTOR3, p_count, false));
	return buffer ? buffer->ptr() : nullptr;
}

template <typename T>
static void execute_array_step(const ArrayStorage::Step &p_step, const ArrayLoopBuffers &p_buffers, int64_t p_count) {
	using Loop = ArrayStorage::Loop;
	const Vector<T> &source = *static_cast<const Vector<T> *>(p_buffers.src);
	if (p_step.op == Loop::SUM) {
		const T *src = source.ptr();
		T sum = VariantInternalAccessor<T>::get(p_step.dst);
		for (int64_t i = 0; i < p_count; i++) {
			if constexpr (std::is_same_v<T, int64_t>) {
				sum = int64_t(uint64_t(sum) + uint64_t(src[i]));
			} else {
				sum += src[i];
			}
		}
		VariantInternalAccessor<T>::set(p_step.dst, sum);
		return;
	}
	T *dst = static_cast<Vector<T> *>(p_buffers.dst)->ptrw();
	const T *src = source.ptr();
	if (p_step.op == Loop::COPY) {
		for (int64_t i = 0; i < p_count; i++) {
			dst[i] = src[i];
		}
	} else if (p_step.op == Loop::ADD || p_step.op == Loop::SUBTRACT) {
		const bool add = p_step.op == Loop::ADD;
		for (int64_t i = 0; i < p_count; i++) {
			if constexpr (std::is_same_v<T, int64_t>) {
				dst[i] = int64_t(add ? uint64_t(dst[i]) + uint64_t(src[i]) : uint64_t(dst[i]) - uint64_t(src[i]));
			} else {
				dst[i] = add ? dst[i] + src[i] : dst[i] - src[i];
			}
		}
	} else if constexpr (!std::is_same_v<T, int64_t>) {
		const double scale = *VariantInternal::get_float(p_step.scale);
		if (p_step.op == Loop::SCALE) {
			for (int64_t i = 0; i < p_count; i++) {
				dst[i] = src[i] * scale;
			}
		} else if (p_step.op == Loop::ADD_SCALED) {
			for (int64_t i = 0; i < p_count; i++) {
				const T delta = src[i] * scale;
				dst[i] += delta;
			}
		} else {
			for (int64_t i = 0; i < p_count; i++) {
				const T delta = src[i] * scale;
				dst[i] -= delta;
			}
		}
	}
}

bool ArrayStorage::try_program(const Step *p_steps, int p_size, int64_t p_count) {
	if (p_count <= 0) {
		return true;
	}
	// Preflight the entire program before touching any destination. A miss
	// must be free to execute the original bytecode from the first element.
	ArrayLoopBuffers buffers[MAX_STEPS];
	for (int i = 0; i < p_size; i++) {
		const Step &step = p_steps[i];
		buffers[i].src = resolve_array_buffer(*step.src, step.element, p_count, false);
		if (!buffers[i].src) {
			return false;
		}
		if (step.op == Loop::SUM) {
			if (int(step.dst->get_type()) != step.element) {
				return false;
			}
			continue;
		}
		buffers[i].dst = resolve_array_buffer(*step.dst, step.element, p_count, true);
		if (!buffers[i].dst) {
			return false;
		}
		if ((step.op == Loop::ADD_SCALED || step.op == Loop::SUBTRACT_SCALED || step.op == Loop::SCALE) &&
				(step.element == Variant::INT || step.scale->get_type() != Variant::FLOAT)) {
			return false;
		}
	}
	// The compiler permits only index i, invariant factors and independent
	// reductions. Statements at distinct indices commute, even for aliases.
	for (int i = 0; i < p_size; i++) {
		const Step &step = p_steps[i];
		switch (step.element) {
			case Variant::INT:
				execute_array_step<int64_t>(step, buffers[i], p_count);
				break;
			case Variant::FLOAT:
				execute_array_step<double>(step, buffers[i], p_count);
				break;
			case Variant::VECTOR2:
				execute_array_step<Vector2>(step, buffers[i], p_count);
				break;
			case Variant::VECTOR3:
				execute_array_step<Vector3>(step, buffers[i], p_count);
				break;
		}
	}
	return true;
}

void ArrayStorage::get_indexed(const Array &p_array, int64_t p_index, Variant *r_value, bool *r_oob) {
	ArrayPrivate *data = get_storage(p_array);
	if (Vector<Variant> *boxed = data->values.load(std::memory_order_acquire)) {
		*r_oob = adjust_array_index(p_index, boxed->size());
		if (!*r_oob) {
			const Variant &element = (*boxed)[p_index];
			// An assignment can release the last reference to the source.
			if (r_value->get_type() == Variant::ARRAY) {
				*r_value = Variant(element);
			} else {
				*r_value = element;
			}
		}
		return;
	}
	data->visit([&](const auto &p_buffer) {
		*r_oob = adjust_array_index(p_index, p_buffer.size());
		if (!*r_oob) {
			auto value = p_buffer[p_index];
			if (r_value->get_type() == data->typed.variant_type) {
				VariantInternalAccessor<decltype(value)>::set(r_value, value);
			} else {
				*r_value = value;
			}
		}
	});
}

void ArrayStorage::set_indexed(Array &p_array, int64_t p_index, const Variant *p_value, bool *r_oob) {
	ArrayPrivate *data = get_storage(p_array);
	if (data->read_only) {
		*r_oob = true;
		return;
	}
	if (data->is_native() && data->typed.variant_type == p_value->get_type()) {
		data->visit([&](auto &p_buffer) {
			*r_oob = adjust_array_index(p_index, p_buffer.size());
			if (!*r_oob) {
				using T = std::remove_pointer_t<decltype(p_buffer.ptrw())>;
				p_buffer.set(p_index, VariantInternalAccessor<T>::get(p_value));
			}
		});
		return;
	}
	*r_oob = adjust_array_index(p_index, p_array.size());
	if (!*r_oob) {
		p_array.set(p_index, *p_value);
	}
}

Variant ArrayStorage::read(const Array &p_array, int p_index) {
	ArrayPrivate *data = get_storage(p_array);
	if (data->is_native()) {
		return data->visit([&](const auto &p_buffer) { return Variant(p_buffer[p_index]); });
	}
	return data->boxed()[p_index];
}

void Array::_ref(const Array &p_from) const {
	ArrayPrivate *_fp = p_from._p;

	ERR_FAIL_NULL(_fp); // Should NOT happen.

	if (_fp == _p) {
		return; // whatever it is, nothing to do here move along
	}

	bool success = _fp->refcount.ref();

	ERR_FAIL_COND(!success); // should really not happen either

	_unref();

	_p = _fp;
}

void Array::_unref() const {
	if (!_p) {
		return;
	}

	if (_p->refcount.unref()) {
		memdelete(_p->read_only);
		memdelete(_p);
	}
	_p = nullptr;
}

Array::Iterator Array::begin() {
	return Iterator(_p->boxed().ptrw(), _p->read_only);
}

Array::Iterator Array::end() {
	return Iterator(_p->boxed().ptrw() + _p->boxed().size(), _p->read_only);
}

Array::ConstIterator Array::begin() const {
	return ConstIterator(_p->boxed().ptr());
}

Array::ConstIterator Array::end() const {
	return ConstIterator(_p->boxed().ptr() + _p->boxed().size());
}

Variant &Array::operator[](int p_idx) {
	if (unlikely(_p->read_only)) {
		*_p->read_only = _p->boxed()[p_idx];
		return *_p->read_only;
	}
	return _p->boxed().write[p_idx];
}

const Variant &Array::operator[](int p_idx) const {
	return _p->boxed()[p_idx];
}

int Array::size() const {
	if (_p->is_native()) {
		return _p->visit([](const auto &p_buffer) { return int(p_buffer.size()); });
	}
	return _p->boxed().size();
}

bool Array::is_empty() const {
	return size() == 0;
}

void Array::clear() {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");
	if (_p->is_native()) {
		_p->visit([](auto &p_buffer) { p_buffer.clear(); });
		return;
	}
	_p->boxed().clear();
	if (_p->values.load(std::memory_order_relaxed) != &_p->array) {
		_p->visit([](auto &p_buffer) { p_buffer.clear(); });
	}
}

bool Array::operator==(const Array &p_array) const {
	return recursive_equal(p_array, 0);
}

bool Array::operator!=(const Array &p_array) const {
	return !recursive_equal(p_array, 0);
}

bool Array::recursive_equal(const Array &p_array, int p_recursion_count) const {
	// Cheap checks
	if (_p == p_array._p) {
		return true;
	}
	const Vector<Variant> &a1 = _p->boxed();
	const Vector<Variant> &a2 = p_array._p->boxed();
	const int size = a1.size();
	if (size != a2.size()) {
		return false;
	}

	// Heavy O(n) check
	if (p_recursion_count > MAX_RECURSION) {
		ERR_PRINT("Max recursion reached");
		return true;
	}
	p_recursion_count++;
	for (int i = 0; i < size; i++) {
		if (!a1[i].hash_compare(a2[i], p_recursion_count, false)) {
			return false;
		}
	}

	return true;
}

bool Array::operator<(const Array &p_array) const {
	int a_len = size();
	int b_len = p_array.size();

	int min_cmp = MIN(a_len, b_len);

	for (int i = 0; i < min_cmp; i++) {
		if (operator[](i) < p_array[i]) {
			return true;
		} else if (p_array[i] < operator[](i)) {
			return false;
		}
	}

	return a_len < b_len;
}

bool Array::operator<=(const Array &p_array) const {
	return !operator>(p_array);
}
bool Array::operator>(const Array &p_array) const {
	return p_array < *this;
}
bool Array::operator>=(const Array &p_array) const {
	return !operator<(p_array);
}

uint32_t Array::hash() const {
	return recursive_hash(0);
}

uint32_t Array::recursive_hash(int p_recursion_count) const {
	if (p_recursion_count > MAX_RECURSION) {
		ERR_PRINT("Max recursion reached");
		return 0;
	}

	uint32_t h = hash_murmur3_one_32(Variant::ARRAY);

	p_recursion_count++;
	for (int i = 0; i < _p->boxed().size(); i++) {
		h = hash_murmur3_one_32(_p->boxed()[i].recursive_hash(p_recursion_count), h);
	}
	return hash_fmix32(h);
}

void Array::operator=(const Array &p_array) {
	if (this == &p_array) {
		return;
	}
	_ref(p_array);
}

void Array::assign(const Array &p_array) {
	const ContainerTypeValidate &typed = _p->typed;
	const ContainerTypeValidate &source_typed = p_array._p->typed;

	if (typed == source_typed || typed.variant_type == Variant::NIL || (source_typed.variant_type == Variant::OBJECT && typed.can_reference(source_typed))) {
		if (typed == source_typed && _p->copy_native(p_array._p)) {
			return;
		}
		// from same to same or
		// from anything to variants or
		// from subclasses to base classes
		_p->boxed() = p_array._p->boxed();
		return;
	}

	const Variant *source = p_array._p->boxed().ptr();
	int size = p_array._p->boxed().size();

	if ((source_typed.variant_type == Variant::NIL && typed.variant_type == Variant::OBJECT) || (source_typed.variant_type == Variant::OBJECT && source_typed.can_reference(typed))) {
		// from variants to objects or
		// from base classes to subclasses
		for (int i = 0; i < size; i++) {
			const Variant &element = source[i];
			if (element.get_type() != Variant::NIL && (element.get_type() != Variant::OBJECT || !typed.validate_object(element, "assign"))) {
				ERR_FAIL_MSG(vformat("Unable to convert array index %d from '%s' to '%s'.", i, Variant::get_type_name(element.get_type()), Variant::get_type_name(typed.variant_type)));
			}
		}
		_p->boxed() = p_array._p->boxed();
		return;
	}
	if (typed.variant_type == Variant::OBJECT || source_typed.variant_type == Variant::OBJECT) {
		ERR_FAIL_MSG(vformat(R"(Cannot assign contents of "Array[%s]" to "Array[%s]".)", Variant::get_type_name(source_typed.variant_type), Variant::get_type_name(typed.variant_type)));
	}

	Vector<Variant> array;
	array.resize(size);
	Variant *data = array.ptrw();

	if (source_typed.variant_type == Variant::NIL && typed.variant_type != Variant::OBJECT) {
		// from variants to primitives
		for (int i = 0; i < size; i++) {
			const Variant *value = source + i;
			if (value->get_type() == typed.variant_type) {
				data[i] = *value;
				continue;
			}
			if (!Variant::can_convert_strict(value->get_type(), typed.variant_type)) {
				ERR_FAIL_MSG(vformat("Unable to convert array index %d from '%s' to '%s'.", i, Variant::get_type_name(value->get_type()), Variant::get_type_name(typed.variant_type)));
			}
			Callable::CallError ce;
			Variant::construct(typed.variant_type, data[i], &value, 1, ce);
			ERR_FAIL_COND_MSG(ce.error, vformat("Unable to convert array index %d from '%s' to '%s'.", i, Variant::get_type_name(value->get_type()), Variant::get_type_name(typed.variant_type)));
		}
	} else if (Variant::can_convert_strict(source_typed.variant_type, typed.variant_type)) {
		// from primitives to different convertible primitives
		for (int i = 0; i < size; i++) {
			const Variant *value = source + i;
			Callable::CallError ce;
			Variant::construct(typed.variant_type, data[i], &value, 1, ce);
			ERR_FAIL_COND_MSG(ce.error, vformat("Unable to convert array index %d from '%s' to '%s'.", i, Variant::get_type_name(value->get_type()), Variant::get_type_name(typed.variant_type)));
		}
	} else {
		ERR_FAIL_MSG(vformat("Cannot assign contents of 'Array[%s]' to 'Array[%s]'.", Variant::get_type_name(source_typed.variant_type), Variant::get_type_name(typed.variant_type)));
	}

	if (_p->is_native()) {
		_p->visit([&](auto &p_buffer) {
			using T = std::remove_pointer_t<decltype(p_buffer.ptrw())>;
			CRASH_COND(p_buffer.resize_initialized(size) != OK);
			T *write = p_buffer.ptrw();
			for (int i = 0; i < size; i++) {
				write[i] = VariantInternalAccessor<T>::get(&array[i]);
			}
		});
		return;
	}
	_p->boxed() = array;
}

void Array::push_back(const Variant &p_value) {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "push_back");
	ERR_FAIL_NULL(value);
	if (_p->is_native()) {
		_p->visit([&](auto &p_buffer) {
			using T = std::remove_pointer_t<decltype(p_buffer.ptrw())>;
			p_buffer.push_back(VariantInternalAccessor<T>::get(value));
		});
		return;
	}
	_p->boxed().push_back(*value);
}

void Array::append_array(const Array &p_array) {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");

	if (!is_typed() || _p->typed.can_reference(p_array._p->typed)) {
		_p->boxed().append_array(p_array._p->boxed());
		return;
	}

	// Pin the source against reentrant mutation during conversion
	const Vector<Variant> source = p_array._p->boxed();
	const Variant *read = source.ptr();

	Vector<Variant> validated_array;
	validated_array.resize(source.size());
	Variant *write = validated_array.ptrw();

	for (int i = 0; i < validated_array.size(); ++i) {
		const Variant *value = _p->typed.validate(read[i], write[i], "append_array");
		ERR_FAIL_NULL(value);
		if (value != &write[i]) {
			write[i] = *value;
		}
	}

	_p->boxed().append_array(validated_array);
}

Error Array::resize(int p_new_size) {
	ERR_FAIL_COND_V_MSG(_p->read_only, ERR_LOCKED, "Array is in read-only state.");
	Variant::Type &variant_type = _p->typed.variant_type;
	if (_p->is_native()) {
		return _p->visit([&](auto &p_buffer) { return p_buffer.resize_initialized(p_new_size); });
	}
	int old_size = _p->boxed().size();
	Error err = _p->boxed().resize_initialized(p_new_size);
	if (!err && variant_type != Variant::NIL && variant_type != Variant::OBJECT) {
		Variant *write = _p->boxed().ptrw();
		for (int i = old_size; i < p_new_size; i++) {
			VariantInternal::initialize(&write[i], variant_type);
		}
	}
	return err;
}

Error Array::reserve(int p_new_size) {
	ERR_FAIL_COND_V_MSG(_p->read_only, ERR_LOCKED, "Array is in read-only state.");
	if (_p->is_native()) {
		return _p->visit([&](auto &p_buffer) { return p_buffer.reserve(p_new_size); });
	}
	return _p->boxed().reserve(p_new_size);
}

Error Array::insert(int p_pos, const Variant &p_value) {
	ERR_FAIL_COND_V_MSG(_p->read_only, ERR_LOCKED, "Array is in read-only state.");
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "insert");
	ERR_FAIL_NULL_V(value, ERR_INVALID_PARAMETER);

	if (p_pos < 0) {
		// Relative offset from the end.
		p_pos = _p->boxed().size() + p_pos;
	}

	ERR_FAIL_INDEX_V_MSG(p_pos, _p->boxed().size() + 1, ERR_INVALID_PARAMETER, vformat("The calculated index %d is out of bounds (the array has %d elements). Leaving the array untouched.", p_pos, _p->boxed().size()));

	return _p->boxed().insert(p_pos, *value);
}

void Array::fill(const Variant &p_value) {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "fill");
	ERR_FAIL_NULL(value);
	if (_p->is_native()) {
		_p->visit([&](auto &p_buffer) {
			using T = std::remove_pointer_t<decltype(p_buffer.ptrw())>;
			p_buffer.fill(VariantInternalAccessor<T>::get(value));
		});
		return;
	}
	_p->boxed().fill(*value);
}

void Array::erase(const Variant &p_value) {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "erase");
	ERR_FAIL_NULL(value);
	_p->boxed().erase(*value);
}

Variant Array::front() const {
	ERR_FAIL_COND_V_MSG(_p->boxed().is_empty(), Variant(), "Can't take value from empty array.");
	return operator[](0);
}

Variant Array::back() const {
	ERR_FAIL_COND_V_MSG(_p->boxed().is_empty(), Variant(), "Can't take value from empty array.");
	return operator[](_p->boxed().size() - 1);
}

Variant Array::pick_random() const {
	ERR_FAIL_COND_V_MSG(_p->boxed().is_empty(), Variant(), "Can't take value from empty array.");
	return operator[](Math::rand() % _p->boxed().size());
}

int Array::find(const Variant &p_value, int p_from) const {
	if (_p->boxed().is_empty()) {
		return -1;
	}
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "find");
	ERR_FAIL_NULL_V(value, -1);

	int ret = -1;

	if (p_from < 0 || size() == 0) {
		return ret;
	}

	for (int i = p_from; i < size(); i++) {
		if (StringLikeVariantComparator::compare(_p->boxed()[i], *value)) {
			ret = i;
			break;
		}
	}

	return ret;
}

int Array::find_custom(const Callable &p_callable, int p_from) const {
	int ret = -1;

	if (p_from < 0 || size() == 0) {
		return ret;
	}

	const Variant *argptrs[1];

	for (int i = p_from; i < size(); i++) {
		const Variant &val = _p->boxed()[i];
		argptrs[0] = &val;
		Variant res;
		Callable::CallError ce;
		p_callable.callp(argptrs, 1, res, ce);
		if (unlikely(ce.error != Callable::CallError::CALL_OK)) {
			ERR_FAIL_V_MSG(ret, vformat("Error calling method from 'find_custom': %s.", Variant::get_callable_error_text(p_callable, argptrs, 1, ce)));
		}

		ERR_FAIL_COND_V_MSG(res.get_type() != Variant::Type::BOOL, ret, "Error calling method from 'find_custom': Return type of callable must be boolean.");
		if (res.operator bool()) {
			return i;
		}
	}

	return ret;
}

int Array::rfind(const Variant &p_value, int p_from) const {
	if (_p->boxed().is_empty()) {
		return -1;
	}
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "rfind");
	ERR_FAIL_NULL_V(value, -1);

	if (p_from < 0) {
		// Relative offset from the end
		p_from = _p->boxed().size() + p_from;
	}
	if (p_from < 0 || p_from >= _p->boxed().size()) {
		// Limit to array boundaries
		p_from = _p->boxed().size() - 1;
	}

	for (int i = p_from; i >= 0; i--) {
		if (StringLikeVariantComparator::compare(_p->boxed()[i], *value)) {
			return i;
		}
	}

	return -1;
}

int Array::rfind_custom(const Callable &p_callable, int p_from) const {
	if (_p->boxed().is_empty()) {
		return -1;
	}

	if (p_from < 0) {
		// Relative offset from the end.
		p_from = _p->boxed().size() + p_from;
	}
	if (p_from < 0 || p_from >= _p->boxed().size()) {
		// Limit to array boundaries.
		p_from = _p->boxed().size() - 1;
	}

	const Variant *argptrs[1];

	for (int i = p_from; i >= 0; i--) {
		const Variant &val = _p->boxed()[i];
		argptrs[0] = &val;
		Variant res;
		Callable::CallError ce;
		p_callable.callp(argptrs, 1, res, ce);
		if (unlikely(ce.error != Callable::CallError::CALL_OK)) {
			ERR_FAIL_V_MSG(-1, vformat("Error calling method from 'rfind_custom': %s.", Variant::get_callable_error_text(p_callable, argptrs, 1, ce)));
		}

		ERR_FAIL_COND_V_MSG(res.get_type() != Variant::Type::BOOL, -1, "Error calling method from 'rfind_custom': Return type of callable must be boolean.");
		if (res.operator bool()) {
			return i;
		}
	}

	return -1;
}

int Array::count(const Variant &p_value) const {
	if (_p->boxed().is_empty()) {
		return 0;
	}
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "count");
	ERR_FAIL_NULL_V(value, 0);

	int amount = 0;
	for (int i = 0; i < _p->boxed().size(); i++) {
		if (StringLikeVariantComparator::compare(_p->boxed()[i], *value)) {
			amount++;
		}
	}

	return amount;
}

bool Array::has(const Variant &p_value) const {
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "use 'has' with");
	ERR_FAIL_NULL_V(value, false);

	return find(*value) != -1;
}

void Array::remove_at(int p_pos) {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");

	if (p_pos < 0) {
		// Relative offset from the end.
		p_pos = _p->boxed().size() + p_pos;
	}

	ERR_FAIL_INDEX_MSG(p_pos, _p->boxed().size(), vformat("The calculated index %d is out of bounds (the array has %d elements). Leaving the array untouched.", p_pos, _p->boxed().size()));

	_p->boxed().remove_at(p_pos);
}

void Array::set(int p_idx, const Variant &p_value) {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "set");
	ERR_FAIL_NULL(value);

	if (_p->is_native()) {
		_p->visit([&](auto &p_buffer) {
			using T = std::remove_pointer_t<decltype(p_buffer.ptrw())>;
			p_buffer.set(p_idx, VariantInternalAccessor<T>::get(value));
		});
		return;
	}
	_p->boxed().write[p_idx] = *value;
}

const Variant &Array::get(int p_idx) const {
	return operator[](p_idx);
}

Array Array::duplicate(bool p_deep) const {
	return recursive_duplicate(p_deep, RESOURCE_DEEP_DUPLICATE_NONE, 0);
}

Array Array::duplicate_deep(ResourceDeepDuplicateMode p_deep_subresources_mode) const {
	return recursive_duplicate(true, p_deep_subresources_mode, 0);
}

Array Array::recursive_duplicate(bool p_deep, ResourceDeepDuplicateMode p_deep_subresources_mode, int p_recursion_count) const {
	Array new_arr;
	new_arr._p->typed = _p->typed;

	if (p_recursion_count > MAX_RECURSION) {
		ERR_PRINT("Max recursion reached");
		return new_arr;
	}

	// Value-only buffers have identical deep and shallow copy semantics.
	if (_p->is_native()) {
		new_arr._p->enable_native();
		if (new_arr._p->copy_native(_p)) {
			return new_arr;
		}
	}
	if (p_deep) {
		bool is_call_chain_end = p_recursion_count == 0;

		p_recursion_count++;
		int element_count = size();
		new_arr.resize(element_count);
		Variant *write = new_arr._p->boxed().ptrw();
		for (int i = 0; i < element_count; i++) {
			write[i] = get(i).recursive_duplicate(true, p_deep_subresources_mode, p_recursion_count);
		}

		// Variant::recursive_duplicate() may have created a remap cache by now.
		if (is_call_chain_end) {
			Resource::_teardown_duplicate_from_variant();
		}
	} else {
		new_arr._p->boxed() = _p->boxed();
	}

	return new_arr;
}

Array Array::slice(int p_begin, int p_end, int p_step, bool p_deep) const {
	Array result;
	result._p->typed = _p->typed;

	ERR_FAIL_COND_V_MSG(p_step == 0, result, "Slice step cannot be zero.");

	const int s = size();

	if (s == 0 || (p_begin < -s && p_step < 0) || (p_begin >= s && p_step > 0)) {
		return result;
	}

	int begin = CLAMP(p_begin, -s, s - 1);
	if (begin < 0) {
		begin += s;
	}
	int end = CLAMP(p_end, -s - 1, s);
	if (end < 0) {
		end += s;
	}

	ERR_FAIL_COND_V_MSG(p_step > 0 && begin > end, result, "Slice step is positive, but bounds are decreasing.");
	ERR_FAIL_COND_V_MSG(p_step < 0 && begin < end, result, "Slice step is negative, but bounds are increasing.");

	int result_size = (end - begin) / p_step + (((end - begin) % p_step != 0) ? 1 : 0);
	result.resize(result_size);

	Variant *write = result._p->boxed().ptrw();
	for (int src_idx = begin, dest_idx = 0; dest_idx < result_size; ++dest_idx) {
		write[dest_idx] = p_deep ? get(src_idx).duplicate(true) : get(src_idx);
		src_idx += p_step;
	}

	return result;
}

Array Array::filter(const Callable &p_callable) const {
	Array new_arr;
	new_arr.resize(size());
	new_arr._p->typed = _p->typed;
	int accepted_count = 0;

	const Variant *argptrs[1];
	Variant *write = new_arr._p->boxed().ptrw();
	for (int i = 0; i < size(); i++) {
		argptrs[0] = &get(i);

		Variant result;
		Callable::CallError ce;
		p_callable.callp(argptrs, 1, result, ce);
		if (ce.error != Callable::CallError::CALL_OK) {
			ERR_FAIL_V_MSG(Array(), vformat("Error calling method from 'filter': %s.", Variant::get_callable_error_text(p_callable, argptrs, 1, ce)));
		}

		if (result.operator bool()) {
			write[accepted_count] = get(i);
			accepted_count++;
		}
	}

	new_arr.resize(accepted_count);

	return new_arr;
}

Array Array::map(const Callable &p_callable) const {
	Array new_arr;
	new_arr.resize(size());

	const Variant *argptrs[1];
	Variant *write = new_arr._p->boxed().ptrw();
	for (int i = 0; i < size(); i++) {
		argptrs[0] = &get(i);

		Callable::CallError ce;
		p_callable.callp(argptrs, 1, write[i], ce);
		if (ce.error != Callable::CallError::CALL_OK) {
			ERR_FAIL_V_MSG(Array(), vformat("Error calling method from 'map': %s.", Variant::get_callable_error_text(p_callable, argptrs, 1, ce)));
		}
	}

	return new_arr;
}

Variant Array::reduce(const Callable &p_callable, const Variant &p_accum) const {
	int start = 0;
	Variant ret = p_accum;
	if (ret == Variant() && size() > 0) {
		ret = front();
		start = 1;
	}

	const Variant *argptrs[2];
	for (int i = start; i < size(); i++) {
		argptrs[0] = &ret;
		argptrs[1] = &get(i);

		Variant result;
		Callable::CallError ce;
		p_callable.callp(argptrs, 2, result, ce);
		if (ce.error != Callable::CallError::CALL_OK) {
			ERR_FAIL_V_MSG(Variant(), vformat("Error calling method from 'reduce': %s.", Variant::get_callable_error_text(p_callable, argptrs, 2, ce)));
		}
		ret = result;
	}

	return ret;
}

bool Array::any(const Callable &p_callable) const {
	const Variant *argptrs[1];
	for (int i = 0; i < size(); i++) {
		argptrs[0] = &get(i);

		Variant result;
		Callable::CallError ce;
		p_callable.callp(argptrs, 1, result, ce);
		if (ce.error != Callable::CallError::CALL_OK) {
			ERR_FAIL_V_MSG(false, vformat("Error calling method from 'any': %s.", Variant::get_callable_error_text(p_callable, argptrs, 1, ce)));
		}

		if (result.operator bool()) {
			// Return as early as possible when one of the conditions is `true`.
			// This improves performance compared to relying on `filter(...).size() >= 1`.
			return true;
		}
	}

	return false;
}

bool Array::all(const Callable &p_callable) const {
	const Variant *argptrs[1];
	for (int i = 0; i < size(); i++) {
		argptrs[0] = &get(i);

		Variant result;
		Callable::CallError ce;
		p_callable.callp(argptrs, 1, result, ce);
		if (ce.error != Callable::CallError::CALL_OK) {
			ERR_FAIL_V_MSG(false, vformat("Error calling method from 'all': %s.", Variant::get_callable_error_text(p_callable, argptrs, 1, ce)));
		}

		if (!(result.operator bool())) {
			// Return as early as possible when one of the inverted conditions is `false`.
			// This improves performance compared to relying on `filter(...).size() >= array_size().`.
			return false;
		}
	}

	return true;
}

struct _ArrayVariantSort {
	_FORCE_INLINE_ bool operator()(const Variant &p_l, const Variant &p_r) const {
		bool valid = false;
		Variant res;
		Variant::evaluate(Variant::OP_LESS, p_l, p_r, res, valid);
		if (!valid) {
			res = false;
		}
		return res;
	}
};

void Array::sort() {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");
	_p->boxed().sort_custom<_ArrayVariantSort>();
}

void Array::sort_custom(const Callable &p_callable) {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");
	_p->boxed().sort_custom<CallableComparator, true>(p_callable);
}

void Array::shuffle() {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");
	const int n = _p->boxed().size();
	if (n < 2) {
		return;
	}
	Variant *data = _p->boxed().ptrw();
	for (int i = n - 1; i >= 1; i--) {
		const int j = Math::rand() % (i + 1);
		SWAP(data[i], data[j]);
	}
}

int Array::bsearch(const Variant &p_value, bool p_before) const {
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "binary search using");
	ERR_FAIL_NULL_V(value, -1);
	return _p->boxed().span().bisect<_ArrayVariantSort>(*value, p_before);
}

int Array::bsearch_custom(const Variant &p_value, const Callable &p_callable, bool p_before) const {
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "binary search with a custom comparator using");
	ERR_FAIL_NULL_V(value, -1);
	return _p->boxed().bsearch_custom<CallableComparator>(*value, p_before, p_callable);
}

void Array::reverse() {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");
	_p->boxed().reverse();
}

void Array::push_front(const Variant &p_value) {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");
	Variant tmp;
	const Variant *value = _p->typed.validate(p_value, tmp, "push_front");
	ERR_FAIL_NULL(value);
	_p->boxed().insert(0, *value);
}

Variant Array::pop_back() {
	ERR_FAIL_COND_V_MSG(_p->read_only, Variant(), "Array is in read-only state.");
	if (!_p->boxed().is_empty()) {
		const int n = _p->boxed().size() - 1;
		const Variant ret = _p->boxed().get(n);
		_p->boxed().resize(n);
		return ret;
	}
	return Variant();
}

Variant Array::pop_front() {
	ERR_FAIL_COND_V_MSG(_p->read_only, Variant(), "Array is in read-only state.");
	if (!_p->boxed().is_empty()) {
		const Variant ret = _p->boxed().get(0);
		_p->boxed().remove_at(0);
		return ret;
	}
	return Variant();
}

Variant Array::pop_at(int p_pos) {
	ERR_FAIL_COND_V_MSG(_p->read_only, Variant(), "Array is in read-only state.");
	if (_p->boxed().is_empty()) {
		// Return `null` without printing an error to mimic `pop_back()` and `pop_front()` behavior.
		return Variant();
	}

	if (p_pos < 0) {
		// Relative offset from the end
		p_pos = _p->boxed().size() + p_pos;
	}

	ERR_FAIL_INDEX_V_MSG(
			p_pos,
			_p->boxed().size(),
			Variant(),
			vformat(
					"The calculated index %s is out of bounds (the array has %s elements). Leaving the array untouched and returning `null`.",
					p_pos,
					_p->boxed().size()));

	const Variant ret = _p->boxed().get(p_pos);
	_p->boxed().remove_at(p_pos);
	return ret;
}

Variant Array::min() const {
	int array_size = size();
	if (array_size == 0) {
		return Variant();
	}

	int min_index = 0;
	Variant is_less;
	for (int i = 1; i < array_size; i++) {
		bool valid;
		Variant::evaluate(Variant::OP_LESS, _p->boxed()[i], _p->boxed()[min_index], is_less, valid);
		if (!valid) {
			return Variant(); //not a valid comparison
		}
		if (bool(is_less)) {
			min_index = i;
		}
	}
	return _p->boxed()[min_index];
}

Variant Array::max() const {
	int array_size = size();
	if (array_size == 0) {
		return Variant();
	}

	int max_index = 0;
	Variant is_greater;
	for (int i = 1; i < array_size; i++) {
		bool valid;
		Variant::evaluate(Variant::OP_GREATER, _p->boxed()[i], _p->boxed()[max_index], is_greater, valid);
		if (!valid) {
			return Variant(); //not a valid comparison
		}
		if (bool(is_greater)) {
			max_index = i;
		}
	}
	return _p->boxed()[max_index];
}

const void *Array::id() const {
	return _p;
}

Array::Array(const Array &p_from, const ContainerType &p_element_type) {
	_p = memnew(ArrayPrivate);
	_p->refcount.init();
	set_typed(p_element_type);
	assign(p_from);
}

Array::Array(const Array &p_from, uint32_t p_type, const StringName &p_class_name, const Variant &p_script) {
	_p = memnew(ArrayPrivate);
	_p->refcount.init();
	set_typed(p_type, p_class_name, p_script);
	assign(p_from);
}

void Array::set_typed(const ContainerType &p_element_type) {
	set_typed(p_element_type.variant_type, p_element_type.class_name, p_element_type.script);
}

void Array::set_typed(uint32_t p_type, const StringName &p_class_name, const Variant &p_script) {
	ERR_FAIL_COND_MSG(_p->read_only, "Array is in read-only state.");
	ERR_FAIL_COND_MSG(_p->boxed().size() > 0, "Type can only be set when array is empty.");
	ERR_FAIL_COND_MSG(_p->refcount.get() > 1, "Type can only be set when array has no more than one user.");
	ERR_FAIL_COND_MSG(_p->typed.variant_type != Variant::NIL, "Type can only be set once.");
	ERR_FAIL_COND_MSG(p_class_name != StringName() && p_type != Variant::OBJECT, "Class names can only be set for type OBJECT");
	Ref<Script> script = p_script;
	ERR_FAIL_COND_MSG(script.is_valid() && p_class_name == StringName(), "Script class can only be set together with base class name");

	_p->typed.variant_type = Variant::Type(p_type);
	_p->typed.class_name = p_class_name;
	_p->typed.script = script;
	_p->typed.where = "TypedArray";
	_p->enable_native();
}

bool Array::is_typed() const {
	return _p->typed.variant_type != Variant::NIL;
}

bool Array::is_same_typed(const Array &p_other) const {
	return _p->typed == p_other._p->typed;
}

bool Array::is_same_instance(const Array &p_other) const {
	return _p == p_other._p;
}

const ContainerType &Array::get_element_type() const {
	return _p->typed;
}

uint32_t Array::get_typed_builtin() const {
	return _p->typed.variant_type;
}

StringName Array::get_typed_class_name() const {
	return _p->typed.class_name;
}

Variant Array::get_typed_script() const {
	return _p->typed.script;
}

Array Array::create_read_only() {
	Array array;
	array.make_read_only();
	return array;
}

void Array::make_read_only() {
	if (_p->read_only == nullptr) {
		_p->read_only = memnew(Variant);
	}
}

bool Array::is_read_only() const {
	return _p->read_only != nullptr;
}

Span<Variant> Array::span() const {
	return _p->boxed().span();
}

Array::Array(const Array &p_from) {
	_p = nullptr;
	_ref(p_from);
}

Array::Array(std::initializer_list<Variant> p_init) {
	_p = memnew(ArrayPrivate);
	_p->refcount.init();
	_p->boxed() = Vector<Variant>(p_init);
}

Array::Array() {
	_p = memnew(ArrayPrivate);
	_p->refcount.init();
}

Array::~Array() {
	_unref();
}

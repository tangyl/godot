/**************************************************************************/
/*  array_storage.h                                                       */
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

#pragma once

#include <cstdint>

class Array;
struct Vector3;
class Variant;

// Internal value-based access. C++ reference APIs keep their normal lifetime.
namespace ArrayStorage {
enum class Loop { COPY, SUM, ADD_SCALED, ADD, SUBTRACT, SUBTRACT_SCALED, SCALE };
constexpr int MAX_STEPS = 8;
struct Step {
	Variant *dst;
	Variant *src;
	Variant *scale;
	Loop op;
	int element;
};
bool try_program(const Step *p_steps, int p_size, int64_t p_count);

// One or two dependent scaled additions. Keep the returned pointers only
// until the end of the callback-free loop. Inputs may alias destinations.
struct Vector3Update {
	Vector3 *dst;
	const Vector3 *src;
	double scale;
};
bool prepare_vector3_updates(const Step *p_steps, int p_size, int64_t p_count, Vector3Update *r_updates);

// Borrow only across a callback-free region that cannot mutate the source.
const Vector3 *borrow_vector3_data(Variant &p_array, int64_t p_count);

void get_indexed(const Array &p_array, int64_t p_index, Variant *r_value, bool *r_oob);
void set_indexed(Array &p_array, int64_t p_index, const Variant *p_value, bool *r_oob);
Variant read(const Array &p_array, int p_index);
}

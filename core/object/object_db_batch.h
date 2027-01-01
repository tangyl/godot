/**************************************************************************/
/*  object_db_batch.h                                                     */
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

#include "modules/modules_enabled.gen.h"

#include <atomic>
#include <cstdint>

class Variant;

// A bounded read of ObjectDB, not an ownership or lifetime guarantee.
// Callers must independently ensure that objects cannot be freed while used.
namespace ObjectDBBatch {
bool validate_non_ref_objects(const Variant *p_values, int p_count);

// A memo of callback-free native position setters, independent of any
// particular array. Only the main thread can populate it, after validating
// the current Variant against ObjectDB. An ID includes the slot generation.
// Atomics allow unrelated worker invalidations to collide harmlessly. They
// do not replace scene-tree threading rules or protect object lifetimes.
class PositionEligibility {
#if defined(MODULE_GDSCRIPT_ENABLED) && !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED) && !defined(_3D_DISABLED)
	static constexpr int CAPACITY = 16384;
	inline static std::atomic<uint64_t> entries[CAPACITY] = {};

public:
	static inline bool contains(uint64_t p_id) {
		return entries[p_id % CAPACITY].load(std::memory_order_relaxed) == p_id;
	}

	static inline void remember(uint64_t p_id) {
		entries[p_id % CAPACITY].store(p_id, std::memory_order_relaxed);
	}

	static inline void invalidate(uint64_t p_id) {
		if (p_id && contains(p_id)) {
			entries[p_id % CAPACITY].store(0, std::memory_order_relaxed);
		}
	}
#else
public:
	static inline void invalidate(uint64_t) {}
#endif
};
}

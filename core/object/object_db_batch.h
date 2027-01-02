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

#include "core/object/object.h"
#include "core/templates/safe_refcount.h"

#include "modules/modules_enabled.gen.h"

#include <atomic>
#include <cstdint>

class Variant;

// A bounded read of ObjectDB, not an ownership or lifetime guarantee.
// Callers must independently ensure that objects cannot be freed while used.
namespace ObjectDBBatch {
// On success, an optional output counts consecutive cached position
// setters at the front of the span. Only request it on the main thread
// outside process groups. A cache miss does not stop identity checks.
bool validate_non_ref_objects(const Variant *p_values, int p_count, int *r_position_prefix = nullptr);

// A positive flag belongs to a live ObjectDB slot. It can only be used
// after checking the Variant's generation and pointer against that slot.
// remove_instance clears it before recycling the slot. Keep the flags in
// stable, lazily allocated pages so ObjectSlot and its free list do not
// grow, and a worker can invalidate without accessing relocatable storage.
class PositionEligibility {
#if defined(MODULE_GDSCRIPT_ENABLED) && !defined(DEBUG_ENABLED) && !defined(TOOLS_ENABLED) && !defined(_3D_DISABLED)
	static constexpr uint32_t PAGE_BITS = 12;
	static constexpr uint32_t FLAGS_PER_PAGE = 1u << PAGE_BITS;
	struct Page {
		SafeFlag flags[FLAGS_PER_PAGE];
	};
	inline static std::atomic<Page *> pages[1u << (OBJECTDB_SLOT_MAX_COUNT_BITS - PAGE_BITS)] = {};

	static Page *allocate_page(uint32_t p_page);

public:
	static inline bool contains(uint64_t p_id) {
		const uint32_t slot = p_id & OBJECTDB_SLOT_MAX_COUNT_MASK;
		const Page *page = pages[slot >> PAGE_BITS].load(std::memory_order_acquire);
		return page && page->flags[slot & (FLAGS_PER_PAGE - 1)].is_set();
	}

	// Only the main thread can set a flag, outside the ObjectDB lock.
	static inline void remember(uint64_t p_id) {
		const uint32_t slot = p_id & OBJECTDB_SLOT_MAX_COUNT_MASK;
		Page *page = pages[slot >> PAGE_BITS].load(std::memory_order_acquire);
		if (unlikely(!page)) {
			page = allocate_page(slot >> PAGE_BITS);
		}
		page->flags[slot & (FLAGS_PER_PAGE - 1)].set();
	}

	static inline void invalidate(uint64_t p_id) {
		if (!p_id || (p_id & OBJECTDB_REFERENCE_BIT)) {
			return;
		}
		const uint32_t slot = p_id & OBJECTDB_SLOT_MAX_COUNT_MASK;
		Page *page = pages[slot >> PAGE_BITS].load(std::memory_order_acquire);
		if (page) {
			SafeFlag &flag = page->flags[slot & (FLAGS_PER_PAGE - 1)];
			if (flag.is_set()) {
				flag.clear();
			}
		}
	}

	static void cleanup();
#else
public:
	static inline bool contains(uint64_t) { return false; }
	static inline void remember(uint64_t) {}
	static inline void invalidate(uint64_t) {}
	static inline void cleanup() {}
#endif
};
}

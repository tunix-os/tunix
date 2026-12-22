// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>

namespace kernel::memory {
// Any CPU, process/boot context, no external spinlocks/preemption exclusions.
// IF is preserved; contended memory locks may temporarily service interrupts.
// No exceptions or implicit global new/delete.
// Power-of-two alignment up to 4096; zero/overflow/OOM returns nullptr.
void* allocate(size_t bytes, size_t alignment = 16);
void* allocate_zeroed(size_t count, size_t bytes, size_t alignment = 16);
// Exact live pointers only; nullptr succeeds. Invalid/interior/double frees fail.
bool deallocate(void* pointer);
// Reclaim idle scratch and bounded empty slab caches; returns backing pages freed.
size_t trim_heap();
bool heap_self_test();
bool prepare_heap_pools(size_t aps);
}

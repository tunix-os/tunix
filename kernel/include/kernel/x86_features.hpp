// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::x86 {
void initialize_pcid(); // IF clear, runtime CR3 installed; also enables SMEP/SMAP/CET after CR0.WP.
void recycle_user_tag();                 // IF clear, before assigning user tag 1 to a space.
void invalidate_page(uintptr_t address); // Both KPTI tags; INVPCID is mandatory.
void flush_local_tlb();                  // Both KPTI tags; no global mappings enabled.
void invalidate_context0();              // INVPCID; valid with PCIDE clear too; no global mappings.
bool hardware_self_test(); // Boot tests after workers start; IF clear on entry/return.
void prefetch_write(const void* pointer);   // Valid mapped kernel storage only.

/**
 * Write back and invalidate the cache lines overlapping resident kernel RAM.
 * Call after CPU-local initialization. The range must stay mapped and stable
 * until return. Each page is fenced before migration can resume. Returns the
 * covered byte count, rounded out to the issuing CPU's line boundaries.
 * Device invalidation and completion remain the caller's responsibility.
 */
size_t flush_cache_range(const void* pointer, size_t bytes);

namespace detail {
/// Visit one page slice, keeping the first and last operands inside the range.
/// CPUID reports units of eight bytes. Invalid geometry uses the minimum stride.
template <class Flush>
size_t flush_lines(const char* start, size_t bytes, size_t reported, Flush flush) {
    if (!bytes)
        return 0;
    const size_t stride = reported >= 8 && !(reported & (reported - 1)) ? reported : 8;
    const size_t skip = reinterpret_cast<uintptr_t>(start) & (stride - 1);
    flush(start);
    size_t offset = stride - skip;
    for (; offset < bytes; offset += stride)
        flush(start + offset);
    return skip + offset;
}
}
}

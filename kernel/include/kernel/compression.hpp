// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::vm::compressed {
constexpr size_t page_bytes = 4096;
enum class Failure : uint8_t { none, savings, resources };
enum class Codec : uint8_t { empty, lz4, repeated_word };
struct Handle;

/** Exclusively borrowed for a single page decode. Keep off task and IRQ stacks. */
struct alignas(64) DecodeScratch {
    /// Snapshot compressed bytes under the store lock; decode after releasing it.
    uint8_t encoded[page_bytes];
};

/** Resident workspace owned by one encoder. May migrate with its owner. */
struct Scratch : DecodeScratch {
    alignas(64) uint8_t state[16416]; ///< Pinned LZ4 v1.10.0 block state.
};

/** Pool observations. charged_bytes includes in-flight allocation reservations,
 * backing frames, packed-segment headers and handle-slab frames. The global VM's
 * page tables/allocator metadata are separate system overhead. */
struct Stats {
    uint64_t charged_bytes, metadata_bytes, encoded_bytes, entries, repeated_entries;
    uint64_t rejected_capacity, rejected_savings, allocation_failures, compacted_objects;
};

bool self_test(); ///< Bootstrap codec/pool qualification; does not enable anonymous reclaim.
/// Changes future admission only. Existing contents survive a reduced/zero cap.
void configure(uint64_t maximum_bytes);
uint64_t limit();
Stats stats();
/** Compress exactly one resident page. Returns one owned handle or nullptr with
 * the original untouched. min_saving includes size-class rounding, not just raw
 * codec output; pool statistics additionally include allocator overhead. */
Handle* compress(Scratch&, const void* page, size_t min_saving = 512, Failure* failure = nullptr);
/// Restore exactly one page. A failed decode must never be published as user data.
bool restore(const Handle&, DecodeScratch&, void* page);
/// Stable per-object footprint, including the handle and rounded codec slot.
size_t footprint(const Handle&);
void retain(Handle*);
void release(Handle*);
/** Move at most maximum objects to denser same-class segments. Readers snapshot
 * under the pool shard; handles remain stable. No allocation or VM reclamation
 * occurs while holding a shard lock. Returns the number of objects moved. */
unsigned compact(unsigned maximum);

namespace detail {
/// True if every word in a stable resident page matches the supplied pattern.
bool repeated_page(const uint8_t* page, uint64_t pattern);
/// Internal codec boundary: encoded contents are immutable after publication.
Handle* store(Codec, const void*, size_t bytes, size_t min_saving, Failure* failure = nullptr);
bool snapshot(const Handle&, void*, size_t capacity, Codec&, size_t& bytes);
}
#if __STDC_HOSTED__ || TUNIX_SELF_TESTS
/// Allocation failure qualification only; SIZE_MAX disables the failpoint.
void test_allocations(size_t);
#endif
}

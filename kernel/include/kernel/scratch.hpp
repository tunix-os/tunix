// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/virtual_memory.hpp>

namespace kernel::memory {
/** Exclusive, explicitly transferred operation storage. Like PageAllocation,
 * copying this token does not duplicate ownership. Release only after all
 * readers (including asynchronous completions) have retired. Borrowed contents
 * are unspecified: initialize every byte before exposing it outside the kernel.
 * Slots are process-independent and may be returned on a different CPU.
 * @see @ref md_docs_2vm-cache "VM and cache ownership"
 */
struct ScratchAllocation : PageAllocation {
    ScratchAllocation() = default;

    // Prepaid driver storage can be represented here, but remains owned by its
    // reserve and must never be passed to release_scratch().
    ScratchAllocation(PageAllocation allocation) : PageAllocation(allocation) {}

    size_t slot = SIZE_MAX;  ///< Origin shard; SIZE_MAX denotes uncached backing.
    uint64_t generation = 0; ///< Reject stale tokens after a pooled extent is borrowed again.
};

/** Sleepable kernel context, no spinlocks. Cache misses allocate ordinary
 * managed pages; no waiting for another borrower. Failure returns an empty token.
 * The page budget covers pooled mappings, including active borrowers.
 * Metadata pressure falls back to an uncached allocation. */
ScratchAllocation acquire_scratch(size_t pages);
/// Prepare per-CPU lookup shards before starting secondary CPUs.
bool prepare_scratch_shards(size_t aps);
/** Return an exclusive token, clearing it on success. Never call for uncertain
 * device retirement. Idle mappings survive return until reuse or trim. */
bool release_scratch(ScratchAllocation&);
/** Reclaim idle entries only; active/preparing borrowers cannot be reclaimed.
 * Allocation and unmapping always occur outside pool locks. */
size_t trim_scratch();
uint64_t scratch_metric(unsigned index); // hits, misses, mapped pool pages
#if TUNIX_SELF_TESTS
// Bootstrap test only, before unrelated storage borrowers exist. Cache hits
// remain available while new backing is refused.
void scratch_deny_backing(bool deny);
#endif
}

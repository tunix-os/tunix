// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::user {
struct Space;

/// User 2 MiB leaves share the lower hierarchy of both KPTI roots. A deposited
/// table retains the 512 ordinary alias and lifetime records while hardware
/// translates the combined range. No extra ownership reference is required.
namespace pmd {
inline constexpr uintptr_t bytes = 1ul << 21;
inline constexpr uintptr_t mask = bytes - 1;
inline constexpr uint64_t large = 1ull << 7;

/// Walk stable ancestors to a base-page PTE or nonpresent token. An
/// optimistic observation needs revalidation before use. Dereferencing
/// the backing needs an IRQ-masked active root or the usual VM leases.
uint64_t translation(uint64_t root, uintptr_t address);

/// Requires a topology lease. Only use when the hardware entry has PS set.
uint64_t* deposit(const Space&, uintptr_t address);

/// Topology writer. Promote a populated, uniform, aligned PTE table. If
/// admission fails all original translations stay valid. The caller supplies
/// ordinary pageable RAM and excludes protected and special mappings.
bool promote(Space&, uintptr_t base, bool unpublished = false);

/// Convert a private writable leaf into shared read-only COW. The parent
/// topology stays exclusive until its final fork-wide TLB acknowledgement.
void write_protect_fork(Space&, uintptr_t base);

/// Topology writer. Restore the ordinary leaf tables overlapping [begin,end)
/// without allocating. Complete invalidation before any subpage can diverge.
void split(Space&, uintptr_t begin, uintptr_t end);

/// Final space reference only. Restore the hierarchy for ordinary destruction.
void retire(Space&);
}
}

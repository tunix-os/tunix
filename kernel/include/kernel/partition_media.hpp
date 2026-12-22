// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/partition.hpp>
#include <kernel/block_cache.hpp>

namespace kernel::file_pages {
struct Domain;
}

namespace kernel::partition {
/** Kernel-only, nonoverlapping volume admission within a shared physical cache
 * epoch. Device-local setup/retirement may sleep; ordinary IO takes no registry
 * lock. Failed final retirement retains the original claim and backing.
 * @see [Shared media and mount lifetime](mount-filesystems.md) */
struct VolumeLease;
/** Explicit administrative probe. Shares a live medium epoch; the reader and
 * catalog are borrowed only during the callback. Never called by observation.
 * On discovery failure, reason distinguishes an absent table from corrupt media,
 * I/O or allocation failure without reopening and rereading the disk. */
long inspect(const block::Device&, long (*)(void*, const Reader&, const Catalog&), void*,
             Error* reason = nullptr);
long acquire_volume(const block::Device&, unsigned partition, bool writable, VolumeLease*&,
                    cache::Object*&, Extent&, uint64_t& epoch, uint64_t& observation,
                    uint64_t& selected);
void retain_volume(VolumeLease&);
long release_volume(VolumeLease&);
/** Destructor-only transfer of an owner whose close failed. Real media failures
 * remain sticky; transient refusal is retained for retry by the next probe/open. */
void abandon_volume(VolumeLease&, long error);
/// Caller holds the physical backing writeback gate. Null withdraws the domain.
void volume_domain(VolumeLease&, file_pages::Domain*);
}

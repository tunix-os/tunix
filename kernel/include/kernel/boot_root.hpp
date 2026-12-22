// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/block_device.hpp>
#include <kernel/partition.hpp>

namespace kernel::vfs {
/// Boot-profile locator. The fstab on this candidate supplies root policy;
/// a root selector must resolve back to this exact admitted partition.
const block::Device* boot_root_candidate(unsigned& partition);

/** Boot-policy snapshot destination. The caller charges and allocates
 * storage once the checked inode size is known. Return nullptr on failure.
 * A zero-byte file still charges its descriptor and skips the data copy. */
struct BootTable {
    void* context;
    char* (*reserve)(void*, size_t bytes);
};

/// Read the complete table under the same unmounted reader lease as its inode.
/// A pending ext4 journal returns ENOTRECOVERABLE until the reader includes replay.
long boot_fstab(const partition::Reader&, const BootTable&);
/// Publish disk, embedded recovery and devfs together after the checker exits.
long activate_boot_root(const block::Device&, unsigned partition, unsigned options, bool ext4);
}

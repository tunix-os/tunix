#pragma once
#include <kernel/block_device.hpp>

namespace kernel::vfs {
/// Boot-profile locator. The fstab on this candidate supplies root policy;
/// a root selector must resolve back to this exact admitted partition.
const block::Device* boot_root_candidate(unsigned& partition);
/// Read bounded configuration without publishing a mount or marking ext2 dirty.
long boot_fstab(const block::Device&, unsigned partition, char* out, size_t capacity,
                size_t& bytes);
/// Publish disk, embedded recovery and devfs together after the checker exits.
long activate_boot_root(const block::Device&, unsigned partition, unsigned options);
}

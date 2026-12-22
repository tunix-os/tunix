// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Directory-locality policy informed by Linux v6.12 fs/ext4/ialloc.c
// find_group_orlov(). Only the initial candidate changes. Allocation still
// revalidates the descriptor, free bit and group lease and can wrap once.
#include <kernel/ext2.hpp>
#include <new>

namespace kernel::ext4 {
Placement::~Placement() {
    ext2::detail::deallocate(summaries_);
}

bool Placement::prepare(uint32_t groups, unsigned shift) {
    ext2::detail::deallocate(summaries_);
    summaries_ = nullptr;
    total_ = {};
    count_ = groups ? ((groups - 1) >> shift) + 1 : 0;
    shift_ = shift;
    if (count_ < 2)
        return true;
    summaries_ =
        static_cast<Counts*>(ext2::detail::allocate(sizeof(Counts) * count_, alignof(Counts)));
    if (!summaries_)
        return false;
    for (unsigned i = 0; i < count_; ++i)
        new (&summaries_[i]) Counts{};
    return true;
}

void Placement::add(Delta change) {
    // Validated at admission and checked by counts() for every edit.
    auto update = [&](Counts& c) {
        c.blocks += change.blocks;
        c.inodes += change.inodes;
        c.directories += change.directories;
    };
    update(summaries_[change.index]);
    update(total_);
}

unsigned Placement::start(unsigned parent, bool top, unsigned hash, unsigned blocks_per_group,
                          unsigned inodes_per_group) const {
    const auto blocks = total_.blocks / count_;
    const auto inodes = total_.inodes / count_;
    if (top) {
        // Spread unrelated directory trees, resolving ties with a hash of
        // the name and this volume's seed. Favour the least crowded flex
        // with at least average free space, including inode capacity.
        uint64_t best = UINT64_MAX;
        unsigned selected = parent;
        for (unsigned i = 0, group = (hash >> 1) % count_; i < count_; ++i) {
            const auto& s = summaries_[group];
            if (s.inodes && s.inodes >= inodes && s.blocks >= blocks && s.directories < best) {
                selected = group << shift_;
                best = s.directories;
                if (!best)
                    break;
            }
            if (++group == count_)
                group = 0;
        }
        return selected;
    }

    // Keep descendants near their parent while there is room. Use the
    // Orlov slack of 1/4 flex for free resources and 1/16 for directories.
    const auto capacity = uint64_t(inodes_per_group) << shift_;
    const auto max_dirs = total_.directories / count_ + capacity / 16;
    const auto spare = (uint64_t(blocks_per_group) << shift_) / 4;
    const auto need_blocks = blocks > spare ? blocks - spare : 0;
    const auto need_inodes = inodes > capacity / 4 ? inodes - capacity / 4 : 1;
    for (unsigned i = 0, group = index(parent); i < count_; ++i) {
        const auto& s = summaries_[group];
        if (s.inodes >= need_inodes && s.blocks >= need_blocks && s.directories < max_dirs)
            return group << shift_;
        if (++group == count_)
            group = 0;
    }
    return parent;
}
}

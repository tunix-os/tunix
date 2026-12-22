// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/fiemap.h>

namespace kernel::vfs {
/**
 * File-relative extent cursor owned by a FIEMAP caller. Input and output
 * use byte offsets. Backends supply increasing, disjoint runs and advance
 * next over holes. Only a bounded quantum may hold the mapping lease.
 * Keep one pending run across lease handoffs so neither chunk boundaries
 * nor the size of the caller's buffer manufacture extra fragmentation.
 */
struct FileExtents {
    static_assert(sizeof(tunix_fiemap) == 32 && sizeof(tunix_fiemap_extent) == 56);
    uint64_t next, end;
    bool attributes, complete = false;
    tunix_fiemap_extent pending{};
    tunix_fiemap_extent results[16]{}; ///< Sub-kilobyte copy window, no file limit.
    unsigned count = 0;

    bool full() const {
        return count == sizeof(results) / sizeof(results[0]);
    }

    /// Append only with space for one completed run. Caller owns the lease.
    void append(uint64_t offset, uint64_t physical, uint64_t length, unsigned flags) {
        if (pending.fe_length && pending.fe_logical + pending.fe_length == offset &&
            pending.fe_physical + pending.fe_length == physical && pending.fe_flags == flags) {
            pending.fe_length += length;
            return;
        }
        if (pending.fe_length)
            results[count++] = pending;
        pending = {offset, physical, length, {}, flags, {}};
    }

    /// Emit the final pending record once there is space. Set LAST only if
    /// the mapping walk proved that there are no later allocations.
    void finish(bool last) {
        if (pending.fe_length) {
            if (full())
                return;
            if (last)
                pending.fe_flags |= TU_FIEMAP_EXTENT_LAST;
            results[count++] = pending;
            pending = {};
        }
        complete = true;
    }
};
}

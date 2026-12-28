// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace tunix::display::virtio {
/** Cache the two directions of a pixel window. Virgl permits one backing per
 * resource. No two resources may hold a translation for the same DMA byte,
 * even when the client uses arbitrary or overlapping offsets. The split is
 * inferred from requests, so legacy clients can still use the entire window. */
class TransferBindings {
    struct Binding {
        uint32_t handle{}, begin{}, end{};
    } direction_[2]{}; // Indexed by the upload flag.

    template <class Detach> static void drop(Binding& b, Detach detach) {
        if (b.handle) {
            detach(b.handle);
            b = {};
        }
    }

public:
    /** Retire the named resource, or both translations on window withdrawal.
     * detach must wait for DETACH_BACKING, including all outstanding fences. */
    template <class Detach> void release(uint32_t handle, Detach detach) {
        for (auto& b : direction_)
            if (!handle || handle == b.handle)
                drop(b, detach);
    }

    /** Return the device-relative byte offset. The caller validates the box
     * against capacity before entering here. Both callbacks must complete
     * synchronously or stop the device path without reusing the backing. */
    template <class Attach, class Detach>
    uint32_t bind(uint32_t handle, bool upload, uint32_t capacity, uint32_t offset, uint32_t bytes,
                  Attach attach, Detach detach) {
        const uint32_t end = offset + bytes;
        for (const auto& b : direction_)
            if (handle == b.handle && b.begin <= offset && end <= b.end)
                return offset - b.begin;

        // Place readbacks above queued uploads. Reclaim a conflicting range
        // before attaching, keeping both upload slots on one device mapping.
        Binding& next = direction_[upload];
        Binding& other = direction_[!upload];
        drop(next, detach);
        constexpr uint32_t page = 4096; // Keep all IOVA subranges page aligned.
        const uint32_t begin = upload ? 0 : offset & ~(page - 1);
        if (handle == other.handle ||
            (other.handle && (upload ? end > other.begin : begin < other.end)))
            drop(other, detach);
        // Uploads alternate between slots. Reads are synchronous and need
        // only one slice, even if the grant still has spare capacity.
        const uint32_t limit =
            upload ? (other.handle ? other.begin : capacity) : (end + page - 1) & ~(page - 1);
        attach(handle, begin, limit - begin);
        next = {handle, begin, limit};
        return offset - begin;
    }
};
}

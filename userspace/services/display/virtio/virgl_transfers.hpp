// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "virgl_layout.hpp"
#include <stdint.h>

namespace tunix::display::virtio {
/** Provider-built COPY_TRANSFER3D. Clients can supply pixels and validated boxes,
 * never a staging handle, a direction flag or an embedded DMA command. */
struct PixelCopy {
    uint32_t words[1 + VIRGL_COPY_TRANSFER3D_SIZE];

    void encode(const tunix_virgl_box& box, uint32_t resource, uint32_t staging) {
        const auto& r = box.rect;
        // A single slice has no layer stride. The staging buffer describes
        // the upload prefix, so its offset stays relative to the grant.
        words[0] = (VIRGL_COPY_TRANSFER3D_SIZE << 16) | VIRGL_CCMD_COPY_TRANSFER3D;
        words[VIRGL_RESOURCE_IW_RES_HANDLE] = resource;
        words[VIRGL_RESOURCE_IW_LEVEL] = box.level;
        words[VIRGL_RESOURCE_IW_USAGE] = 0;
        words[VIRGL_RESOURCE_IW_STRIDE] = box.stride;
        words[VIRGL_RESOURCE_IW_LAYER_STRIDE] = 0;
        words[VIRGL_RESOURCE_IW_X] = r.x;
        words[VIRGL_RESOURCE_IW_Y] = r.y;
        words[VIRGL_RESOURCE_IW_Z] = box.z;
        words[VIRGL_RESOURCE_IW_W] = r.width;
        words[VIRGL_RESOURCE_IW_H] = r.height;
        words[VIRGL_RESOURCE_IW_D] = 1;
        words[VIRGL_COPY_TRANSFER3D_SRC_RES_HANDLE] = staging;
        words[VIRGL_COPY_TRANSFER3D_SRC_RES_OFFSET] = uint32_t(box.offset);
        words[VIRGL_COPY_TRANSFER3D_FLAGS] = VIRGL_COPY_TRANSFER3D_FLAGS_SYNCHRONIZED;
    }
};

static_assert(sizeof(PixelCopy) == TU_VIRGL_UPLOAD_BYTES);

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

        // A large earlier request can leave megabytes of unused capacity.
        // Start with the pages actually touched. If one producer rotates
        // through several slices of a resource, keep their span attached.
        Binding& next = direction_[upload];
        Binding& other = direction_[!upload];
        constexpr uint32_t page = 4096; // Keep all IOVA subranges page aligned.
        uint32_t begin = offset & ~(page - 1);
        uint32_t limit = (end + page - 1) & ~(page - 1);
        if (upload && next.handle == handle) {
            if (begin > next.begin)
                begin = next.begin;
            if (limit < next.end)
                limit = next.end;
        }
        drop(next, detach);
        if (handle == other.handle || (other.handle && begin < other.end && other.begin < limit))
            drop(other, detach);
        // Both the window and its high end are page aligned.
        if (limit > capacity)
            limit = capacity;
        attach(handle, begin, limit - begin);
        next = {handle, begin, limit};
        return offset - begin;
    }
};
}

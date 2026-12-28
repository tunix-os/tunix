// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/render_memory.h>
#include "control.hpp"
#include "surface_arena.hpp"
#include "virgl_layout.hpp"
#include <tunix/display_surface.h>
#include <sys/ioctl.h>
#include <string.h>
#include <unistd.h>

namespace tunix::display::virtio {

/** One VirGL buffer with host storage. The render registry serializes aperture
 * allocation. Device handles and offsets never come from the client. */
struct VirglStorage {
    SurfaceArena::Extent extent;
    uint64_t identity{};

    /** This protocol grants a coherent buffer even for a persistent-only
     * request. Whole pages include the last byte of padding, so initialize
     * the padded allocation before publishing any alias. */
    static int layout(tunix_virgl_image& image, const virgl_caps_v2& caps, uint64_t& bytes) {
        constexpr unsigned flags =
            VIRGL_RESOURCE_FLAG_MAP_PERSISTENT | VIRGL_RESOURCE_FLAG_MAP_COHERENT;
        if (image.target != buffer || !(image.flags & VIRGL_RESOURCE_FLAG_MAP_PERSISTENT) ||
            (image.flags & ~flags) || (image.bind & VIRGL_BIND_CUSTOM) ||
            image.width > INT32_MAX - 4095)
            return EINVAL;
        image.flags = 0;
        image.width = (image.width + 4095) & ~4095u;
        return validate_image(image, caps, bytes);
    }

    /** Bind the host-side pipe object to a device-wide name. Only this
     * provider may issue PIPE_RESOURCE_CREATE or consume its pending ID. */
    template <class Driver>
    static int create(Driver& driver, uint32_t context, uint32_t handle,
                      const tunix_virgl_image& image) {
        struct {
            Header header;
            uint32_t bytes, padding;
            uint32_t words[1 + VIRGL_PIPE_RES_CREATE_SIZE];
        } pipe{};

        pipe.bytes = sizeof(pipe.words);
        auto& words = pipe.words;
        words[0] = VIRGL_CMD0(VIRGL_CCMD_PIPE_RESOURCE_CREATE, 0, VIRGL_PIPE_RES_CREATE_SIZE);
        words[VIRGL_PIPE_RES_CREATE_TARGET] = image.target;
        words[VIRGL_PIPE_RES_CREATE_FORMAT] = image.format;
        words[VIRGL_PIPE_RES_CREATE_BIND] = image.bind;
        words[VIRGL_PIPE_RES_CREATE_WIDTH] = image.width;
        words[VIRGL_PIPE_RES_CREATE_HEIGHT] = image.height;
        words[VIRGL_PIPE_RES_CREATE_DEPTH] = image.depth;
        words[VIRGL_PIPE_RES_CREATE_ARRAY_SIZE] = image.layers;
        words[VIRGL_PIPE_RES_CREATE_FLAGS] =
            VIRGL_RESOURCE_FLAG_MAP_PERSISTENT | VIRGL_RESOURCE_FLAG_MAP_COHERENT;
        words[VIRGL_PIPE_RES_CREATE_BLOB_ID] = handle;
        bool rejected = false;
        if (!driver.render_command(pipe, gpu_cmd::submit_3d, context, &rejected)) {
            if (!rejected)
                _exit(1);
            return ENOMEM;
        }

        // RESOURCE_CREATE_BLOB with HOST3D and USE_MAPPABLE. No shareable
        // or cross-device flags, guest memory entries or client-supplied ID.
        struct {
            Header header;
            uint32_t id, memory, flags, entries;
            uint64_t blob, size;
        } cmd{{}, handle, 2, 1, 0, handle, image.width};

        if (!driver.render_command(cmd, gpu_cmd::create_blob, context, &rejected)) {
            if (!rejected)
                _exit(1);
            return ENOMEM;
        }
        return 0;
    }

    template <class Driver> int publish(Driver& driver, int fd, uint32_t handle, void* lane) {
        uint32_t cache;
        if (const int error = driver.map_storage(handle, extent.offset, cache))
            return error;
        tunix_display_surface loan{1, sizeof(loan), 0, fd, extent.offset, extent.bytes, 0, 0};
        switch (cache) {
        case 1: // VIRTIO_GPU_MAP_CACHE_CACHED
            loan.operation = TU_RENDER_WINDOW_OFFER_WB;
            break;
        case 2:
            loan.operation = TU_RENDER_WINDOW_OFFER_UC;
            break;
        case 3:
            loan.operation = TU_RENDER_WINDOW_OFFER_WC;
            break;
        }
        if (!loan.operation || ioctl(0, TU_RENDER_WINDOW_IOCTL, &loan)) {
            const auto error = loan.operation ? errno : ENOTSUP;
            driver.unmap_storage(handle);
            return error;
        }
        identity = loan.identity;
        memcpy(lane, &identity, sizeof(identity));
        return 0;
    }

    template <class Driver> void withdraw(Driver& driver, uint32_t handle) {
        tunix_display_surface loan{1, sizeof(loan), TU_RENDER_WINDOW_WITHDRAW, -1, 0, 0, identity,
                                   0};
        if (ioctl(0, TU_RENDER_WINDOW_IOCTL, &loan) && errno != ENOENT)
            _exit(1);
        driver.unmap_storage(handle);
    }
};
}

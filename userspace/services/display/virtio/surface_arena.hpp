// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace tunix::display::virtio {
/** Owner-local ledger for one protected arena. Reserve on modeset/enrollment,
 * never on presentation. Queue bytes precede begin; each surface gets whole
 * pages and private command space follows its packed pixels. A retiring front
 * stays linked through both CPU withdrawal and the final device fence. */
class SurfaceArena {
public:
    struct Extent {
        uint64_t offset{}, pixel_bytes{}, command_offset{}, bytes{};
        uint32_t resource{};
        Extent() = default;
        Extent(const Extent&) = delete;

    private:
        friend class SurfaceArena;
        Extent* next{};
        Extent** link{};
        SurfaceArena* owner{};
    };

    SurfaceArena() = default;
    SurfaceArena(const SurfaceArena&) = delete;

    bool initialize(uint64_t begin, uint64_t end, SurfaceArena* resource_owner = nullptr) {
        if (end_ || !begin || begin >= end || ((begin | end) & 4095))
            return false;
        resource_owner_ = resource_owner ? resource_owner : this;
        begin_ = begin;
        end_ = end;
        return true;
    }

    // GPU resource IDs share one device-wide namespace with offscreen targets.
    // The queue owner serializes issuance with scanout reservation.
    uint32_t issue_resource() {
        auto& serial = resource_owner_->last_resource_;
        return serial == UINT32_MAX ? 0 : ++serial;
    }

    bool reserve(uint32_t width, uint32_t height, size_t command_pages, Extent& reservation,
                 uint64_t extra_pixel_bytes = 0) {
        const uint64_t stride = uint64_t(width) * 4;
        if (!end_ || reservation.owner || !stride || !height || height > UINT32_MAX / stride ||
            resource_owner_->last_resource_ == UINT32_MAX || !command_pages ||
            command_pages > end_ / 4096)
            return false;
        const auto pixels = stride * height;
        if (extra_pixel_bytes > UINT64_MAX - pixels - 4095)
            return false;
        const auto aligned = (pixels + extra_pixel_bytes + 4095) & ~uint64_t(4095);
        const uint64_t commands = command_pages * uint64_t(4096);
        if (aligned > end_ - commands)
            return false;
        if (!reserve_bytes(aligned + commands, reservation))
            return false;
        reservation.pixel_bytes = pixels;
        reservation.command_offset = aligned;
        reservation.resource = issue_resource();
        return true;
    }

    /** Reserve a driver-private DMA slice without consuming a resource ID. */
    bool reserve_bytes(uint64_t bytes, Extent& reservation) {
        if (!end_ || reservation.owner || !bytes || bytes % 4096)
            return false;
        uint64_t cursor = begin_;
        Extent** insert = &first_;
        while (*insert && (*insert)->offset - cursor < bytes) {
            cursor = (*insert)->offset + (*insert)->bytes;
            insert = &(*insert)->next;
        }
        if (bytes > end_ - cursor)
            return false;
        reservation.offset = cursor;
        reservation.bytes = bytes;
        reservation.owner = this;
        reservation.link = insert;
        reservation.next = *insert;
        if (*insert)
            (*insert)->link = &reservation.next;
        *insert = &reservation;
        return true;
    }

    bool release(Extent& extent) {
        if (extent.owner != this)
            return false;
        *extent.link = extent.next;
        if (extent.next)
            extent.next->link = extent.link;
        extent.link = nullptr;
        extent.next = nullptr;
        extent.owner = nullptr;
        extent.resource = 0;
        return true;
    }

private:
    uint64_t begin_{}, end_{};
    uint32_t last_resource_{};
    SurfaceArena* resource_owner_{};
    Extent* first_{};
};
}

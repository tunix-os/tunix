// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/virtio_ring_layout.hpp>

namespace tunix::virtio_gpu {
// A request and reply can be live at once. The largest commands in the 2D
// profile are TRANSFER_TO_HOST_2D and RESP_OK_EDID respectively.
constexpr size_t command_bytes = 56, response_bytes = 1056;
constexpr size_t queue_bytes(unsigned depth) {
    const auto ring = virtio::RingLayout::for_depth(depth);
    return depth >= 2 && ring.bytes ? virtio::align(ring.bytes, 8) +
        depth / 2 * (command_bytes + response_bytes) : 0;
}
// The trusted render fixture reserves a command page and a separate transfer page beyond the inline slots.
// Surface offers start after this page-aligned private region.
constexpr size_t private_bytes(unsigned depth, bool render_fixture) {
    return virtio::align(queue_bytes(depth), 4096) + (render_fixture ? 8192 : 0);
}
}

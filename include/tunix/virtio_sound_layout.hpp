// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/virtio_ring_layout.hpp>
#include <stdint.h>

namespace tunix::virtio::sound {
/// VirtIO 1.3 section 5.14. The four queues carry any number of PCM streams.
enum Queue : unsigned { control, events, tx, rx, queue_count };

constexpr unsigned page = 4096;
constexpr unsigned event_bytes = 8;
constexpr unsigned packet_bytes = page;
constexpr unsigned payload_bytes = packet_bytes - 16; // stream id, alignment, status.

struct Region {
    size_t ring, data;
    uint16_t depth, doorbell;
};

/** Each transfer owns a pair of descriptors until completion. One page per
 * transfer, including headers. A hardware period is negotiated to fit that
 * packet. Ring sizes are read separately and can be different on every queue.
 */
struct Layout {
    Region queues[queue_count]{};
    size_t bytes{};

    constexpr bool build(uint64_t depths, uint64_t notifications, size_t window) {
        size_t next = 0;
        for (unsigned i = 0; i < queue_count; ++i) {
            const auto depth = uint16_t(depths >> (16 * i));
            const auto bell = uint16_t(notifications >> (16 * i));
            const auto split = RingLayout::for_depth(depth);
            if (!split.bytes || (i != events && depth < 2) || (bell & 1) ||
                size_t(bell) + 2 > window)
                return false;
            auto& region = queues[i];
            region = {next, align(next + split.bytes, 64), depth, bell};
            const size_t buffers = i == control  ? page
                                   : i == events ? depth * event_bytes
                                                 : size_t(depth / 2) * packet_bytes;
            next = align(region.data + buffers, page);
        }
        bytes = next;
        return true;
    }
};

constexpr size_t dma_ceiling() {
    Layout max{};
    return max.build(UINT64_C(0x8000800080008000), 0, page) ? max.bytes : 0;
}
} // namespace tunix::virtio::sound

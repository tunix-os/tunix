// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/virtio_ring_layout.hpp>

namespace tunix::virtio_net {
// Reviewed notify aperture with one 16-bit notification every four bytes.
// The control queue follows all RX/TX pairs advertised by the device.
inline constexpr size_t notify_bytes = 4096, notify_stride = 4;
inline constexpr unsigned notify_slots = notify_bytes / notify_stride;
inline constexpr unsigned maximum_pairs = (notify_slots - 1) / 2;
inline constexpr size_t control_bytes = 4096;

inline constexpr size_t page_bytes = 4096, buffer_bytes = 2048;
using virtio::align;
using virtio::RingLayout;
using virtio::split_maximum_depth;
using virtio::valid_depth;

/** One RX/TX pair. Each packet buffer stays inside a single 4 KiB DMA page.
 * The pair's extent rounds to pages so grants can concatenate independent
 * CPU and IOVA mappings without sharing a private control frame.
 */
struct PairLayout {
    RingLayout receive{}, transmit{};
    size_t tx_ring = 0, rx_data = 0, tx_data = 0, bytes = 0;

    static constexpr PairLayout for_depths(unsigned receive_depth, unsigned transmit_depth) {
        const auto receive = RingLayout::for_depth(receive_depth);
        const auto transmit = RingLayout::for_depth(transmit_depth);
        if (!receive.bytes || !transmit.bytes)
            return {};
        const auto tx_ring = align(receive.bytes, 16);
        const auto rx_data = align(tx_ring + transmit.bytes, page_bytes);
        const auto tx_data = rx_data + receive_depth * buffer_bytes;
        return {receive, transmit, tx_ring, rx_data, tx_data,
                align(tx_data + transmit_depth * buffer_bytes, page_bytes)};
    }
};
}

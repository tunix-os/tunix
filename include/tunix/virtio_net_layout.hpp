#pragma once
#include <stddef.h>

namespace tunix::virtio_net {
// Reviewed notify aperture with one 16-bit notification every four bytes.
// The control queue follows all RX/TX pairs advertised by the device.
inline constexpr size_t notify_bytes = 4096, notify_stride = 4;
inline constexpr unsigned notify_slots = notify_bytes / notify_stride;
inline constexpr unsigned maximum_pairs = (notify_slots - 1) / 2;
inline constexpr size_t control_bytes = 4096;

inline constexpr size_t page_bytes = 4096, buffer_bytes = 2048;
inline constexpr unsigned split_maximum_depth = 32768;

constexpr bool valid_depth(unsigned depth) {
    return depth && depth <= split_maximum_depth && !(depth & (depth - 1));
}

constexpr size_t align(size_t bytes, size_t alignment) {
    return (bytes + alignment - 1) & ~(alignment - 1);
}

/** Modern split ring geometry shared by the kernel and its signed driver.
 * Offsets are in DMA bytes. The event words remain reserved even when the
 * event-index feature is absent.
 */
struct RingLayout {
    size_t available = 0, used = 0, bytes = 0;

    static constexpr RingLayout for_depth(unsigned depth) {
        if (!valid_depth(depth))
            return {};
        const size_t available = 16 * depth;
        const size_t used = align(available + 6 + 2 * depth, 4);
        return {available, used, used + 6 + 8 * depth};
    }
};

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

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace tunix::rtl8169 {
/** Internal hardware layout shared by the trusted provider and userspace queue
 * owner. This is not a syscall/wire ABI. Each descriptor has one private packet
 * buffer; CPU ownership changes only after observing hardware's OWN bit clear.
 * Queue construction precedes START_IO; backing outlives grant retirement.
 */
struct alignas(16) Descriptor {
    uint32_t command;
    uint32_t options;
    uint64_t address;
};

static_assert(sizeof(Descriptor) == 16 && alignof(Descriptor) == 16);
// Reserve RX coverage for a three-millisecond scheduling gap at this MAC's
// maximum line rate (full-size Ethernet traffic). TX retirement has a separate
// ownership budget and does not need an equally deep ring.
constexpr unsigned rx_depth(unsigned megabits) {
    unsigned depth = 1;
    while (depth * 1518u * 8 < megabits * 3000u)
        depth *= 2;
    return depth;
}
inline constexpr unsigned rx_descriptors = rx_depth(1000);
inline constexpr unsigned tx_descriptors = 64;
inline constexpr unsigned buffer_bytes = 2048;
inline constexpr unsigned max_frame = 1514;
inline constexpr uint64_t iova = 0x1000;
inline constexpr size_t rx_ring = 0;
inline constexpr size_t tx_ring = rx_descriptors * sizeof(Descriptor);
inline constexpr size_t tally = tx_ring + tx_descriptors * sizeof(Descriptor);
inline constexpr size_t rx_buffers = (tally + 256 + 4095) & ~size_t{4095};
inline constexpr size_t tx_buffers = rx_buffers + rx_descriptors * buffer_bytes;
inline constexpr size_t arena_bytes = tx_buffers + tx_descriptors * buffer_bytes;
static_assert(!(tally % 64) && tally + 256 <= rx_buffers);
static_assert(!(arena_bytes % 4096));
inline constexpr uint32_t own = 1u << 31, ring_end = 1u << 30;
inline constexpr uint32_t first_fragment = 1u << 29, last_fragment = 1u << 28;
inline constexpr uint32_t length_mask = 0x3fff;

/// PCI revision alone is insufficient: reject other RTL8168 silicon before reset.
inline constexpr bool supported_xid(uint32_t tx_config) {
    return ((tx_config >> 20) & 0x7cf) == 0x541;
}
}

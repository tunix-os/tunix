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
inline constexpr unsigned descriptors = 64;
inline constexpr unsigned buffer_bytes = 2048;
inline constexpr unsigned max_frame = 1514;
inline constexpr uint64_t iova = 0x1000;
inline constexpr size_t rx_ring = 0;
inline constexpr size_t tx_ring = descriptors * sizeof(Descriptor);
inline constexpr size_t rx_buffers = 4096;
inline constexpr size_t tx_buffers = rx_buffers + descriptors * buffer_bytes;
inline constexpr size_t arena_bytes = tx_buffers + descriptors * buffer_bytes;
static_assert(tx_ring + descriptors * sizeof(Descriptor) <= rx_buffers);
static_assert(!(arena_bytes % 4096));
inline constexpr uint32_t own = 1u << 31, ring_end = 1u << 30;
inline constexpr uint32_t first_fragment = 1u << 29, last_fragment = 1u << 28;
inline constexpr uint32_t length_mask = 0x3fff;

/// PCI revision alone is insufficient: reject other RTL8168 silicon before reset.
inline constexpr bool supported_xid(uint32_t tx_config) {
    return ((tx_config >> 20) & 0x7cf) == 0x541;
}
}

#pragma once
#include <stddef.h>

namespace tunix::virtio_net {
// Reviewed notify aperture with one 16-bit notification every four bytes.
// The control queue follows all RX/TX pairs advertised by the device.
inline constexpr size_t notify_bytes = 4096, notify_stride = 4;
inline constexpr unsigned notify_slots = notify_bytes / notify_stride;
inline constexpr unsigned maximum_pairs = (notify_slots - 1) / 2;
inline constexpr size_t pair_bytes = 73728, control_bytes = 4096;
}

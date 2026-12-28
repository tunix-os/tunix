// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_admission.hpp>

namespace kernel::device::gpu {
/** QEMU virtio-vga's modern notify page. Acquisition must match these bytes
 * to the live notify capability and exclude VGA, common and MSI-X registers.
 * This policy is an authority ceiling. The provider must derive and charge
 * the actual DMA extent from its queues and requested surfaces. */
inline constexpr RegisterRegion doorbell[]{{0x3000, 4096, 2, true}};
inline constexpr uint64_t arena_ceiling = uint64_t(1) << 32;
inline constexpr DevicePolicy virtio_policy{
    5,
    0x1af4,
    0x1050,
    0x030000,
    1,
    1,
    doorbell,
    1,
    "virtio-vga 2D scanout and notify; kernel-owned VGA, configuration, IRQ and reset",
    {arena_ceiling, {4096, 4096 + arena_ceiling}, 1, 1, device_read | device_write},
#ifdef TUNIX_RENDER_REFERENCE_TEST
    "render",
#else
    "virtio-gpu",
#endif
    "gpu"};
}

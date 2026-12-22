// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_admission.hpp>

namespace kernel::device::intel_display {
/// Ceiling from the 32-bit GGTT address space on this IP. Each admitted
/// instance derives its actual span from GGMS and the retained firmware map.
inline constexpr uint64_t address_space_bytes = uint64_t(1) << 32;
inline constexpr DevicePolicy policy{
    6,
    0x8086,
    0x46d0,
    0x030000,
    0,
    UINT8_MAX,
    nullptr,
    0,
    "Intel integrated display surfaces with kernel-owned GGTT and VT-d",
    // A GGTT-sized IOVA window follows the below-4-GiB stolen reservation.
    {address_space_bytes, {4096, 2 * address_space_bytes}, 1, 0, device_read},
    "intel-gpu",
    nullptr};
}

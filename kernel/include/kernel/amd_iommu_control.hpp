// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::iommu {
// AMD IOMMU specification, MMIO 0018h: Coherent, BlkStopMrkEn and EPHEn
// select modes without starting translation or queues. Stop-marker filtering
// can already be set at reset. Preserve these modes across table installation.
constexpr bool amd_cold_engine(uint64_t control, uint64_t status, uint64_t features) {
    uint64_t idle_modes = 1ull << 10;
    if (features & (1ull << 44)) // BlkStopMrkSup
        idle_modes |= 1ull << 41;
    if (features & (1ull << 50)) // EPHSup
        idle_modes |= 1ull << 45;
    return !(control & ~idle_modes) && status == 0 && features != UINT64_MAX;
}
}

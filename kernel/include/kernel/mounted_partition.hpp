// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::block {
/// Descriptive identity captured under the selected partition's registry lease.
/// Disk ordinals do not recycle on unplug. No field grants device access.
struct MountedPartition {
    uint64_t observation = 0;
    uint32_t disk = 0;   ///< Zero-based disk ordinal.
    uint32_t number = 0; ///< One-based table slot. Zero for non-partition mounts.
};
}

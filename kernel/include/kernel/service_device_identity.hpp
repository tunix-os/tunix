// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::service_instance {
/** Trusted boot catalog identity, not a transferable device capability.
 * Zero selects no device for software services. Both fields are mandatory for a
 * hardware binding; retaining this value never bypasses current group admission,
 * ownership, grant or DMA retirement checks. Catalog records do not recycle within
 * an epoch. A restart must match both fields, never just the provider's policy.
 */
struct DeviceIdentity {
    uint64_t epoch = 0, record = 0;

    bool valid() const {
        return epoch && record;
    }

    bool empty() const {
        return !epoch && !record;
    }

    bool operator==(const DeviceIdentity&) const = default;
};
}

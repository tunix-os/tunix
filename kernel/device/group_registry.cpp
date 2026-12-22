// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_admission.hpp>

namespace kernel::device {
namespace {
constinit GroupClaims groups;
bool ready;
}

GroupClaims& platform_group_claims() {
    return groups;
}

bool initialize_platform_group_claims() {
    if (!ready)
        ready = groups.initialize(pci::platform_discovery(), pci::platform_catalog());
    return ready;
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_runtime.hpp>

namespace kernel::device::intel_display {
/// Boot-only enrollment after VT-d activation. One candidate per proved requester.
void enroll(iommu::Engine*, const iommu::TakeoverPlan&, const pci::Inventory&, pci::Config);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/iommu_platform.hpp>
#include <kernel/pci.hpp>

namespace kernel::usb::xhci {
// Trusted platform callback only, after complete retained resource/group
// ownership and controller quiescence. No userspace authority is produced.
bool retain(size_t inventory_index, uint64_t bar, size_t bytes);
bool enroll(iommu::Engine*, size_t, const iommu::TakeoverPlan&, pci::Config);
/// Called after remapping is active. Open upstream forwarding for each owned endpoint.
bool startup_test(pci::Config, bool (*open_path)(iommu::Engine&, pci::Config, size_t));
}

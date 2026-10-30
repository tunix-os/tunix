#pragma once
#include <kernel/iommu_platform.hpp>
#include <kernel/pci.hpp>

namespace kernel::usb::xhci {
// Trusted platform callback only, after complete retained resource/group
// ownership and controller quiescence. No userspace authority is produced.
bool retain(size_t inventory_index, uint64_t bar, size_t bytes);
bool enroll(iommu::Engine*, size_t, const iommu::TakeoverPlan&, pci::Config, bool physical);
bool startup_test();
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci_catalog.hpp>
#include <kernel/pci_resources.hpp>

namespace kernel::pci {
// Trusted kernel procedures, never userspace assertions. describe() is read-only
// and supplies complete assigned extents after firmware/driver ownership handoff.
// It must explicitly review diagnostic/incomplete capability coverage for this
// device (e.g. a known conventional PCI endpoint); unknown devices are refused.
// quiesce() runs with configuration and all extents reserved. It must stop sources,
// drain DMA and silence IRQs using device-specific evidence, not just BME clear.
// The caller serializes the control plane and holds the discovery epoch stable.
struct AcquisitionProvider {
    void* context;
    bool (*describe)(void*, const Function&, Bar*, size_t& count);
    bool (*quiesce)(void*, ConfigWriter, const Function&);
};

struct AcquisitionClaims {
    void* context;
    bool (*configuration)(void*, size_t function, uint64_t owner);
    bool (*resource)(void*, size_t function, const Bar&, uint64_t owner, device::ResourceToken&);
};
enum class AcquisitionState { empty, claimed, quiescing, probing, acquired, retained };

struct DeviceAcquisition {
    AcquisitionState state = AcquisitionState::empty;
    uint64_t epoch = 0, record = 0, owner = 0;
    Bar extents[6]{};
    size_t count = 0;
    device::ResourceToken claims[6]{};
    BarProbe probe{};
    bool hardware_published = false;
    bool firmware_display = false; ///< Verified containment of the complete active framebuffer.
};

/** Boot-only publication after quiescence and final resource reservation.
 * Publish in catalog order. The producer retains immutable records until
 * shutdown. Readers use the catalog epoch and cannot observe stale records. */
bool retain_acquisition(const Catalog&, const DeviceAcquisition&);
const DeviceAcquisition* retained_acquisition(uint64_t epoch, uint64_t record);

// On failure after attempted ownership reservation the record is terminal and
// retained. Success restores assigned decoding with BME off; it grants neither
// DMA activation nor MMIO/IRQ authority to a userspace service.
bool acquire_device(const Catalog&, const Inventory&, uint64_t epoch, uint64_t record,
                    uint64_t owner, ConfigWriter, AcquisitionProvider, AcquisitionClaims,
                    DeviceAcquisition&);
}

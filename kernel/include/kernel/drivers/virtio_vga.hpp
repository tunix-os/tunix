// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci_acquisition.hpp>

namespace kernel::display::virtio_vga {
/// Explicit native-display boot selection on a reviewed virtio-vga function.
bool requested(const pci::Function&);
/// Prove the live GOP aperture without interrupting scanout or probing its BAR.
bool acquire(pci::ConfigWriter, const pci::Inventory&, size_t, pci::AcquisitionClaims,
             pci::DeviceAcquisition&);
}

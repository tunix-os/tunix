// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/usb/xhci_capability.hpp>

namespace kernel::usb::xhci {
// All addresses are IOVAs in the controller's registered, retained DMA domain.
// Caller must initialize the DCBAA/scratchpads, empty rings and ERST, install
// remapped interrupt delivery, and retain every page before invoking start.
// The platform owner exclusively owns the complete controller reset scope.
struct BootMemory {
    uint64_t dcbaa, commands, events, erst;
    uint32_t event_entries;
    uint8_t slots;
    uint16_t event_segments = 1;
};

// ControllerStart retains publication even if a write or readback fails. This
// helper never frees DMA backing, clears bus mastering or rolls back a reset.
struct ControllerStart {
    device::ControllerStop transition;
    uint32_t failed_offset = 0;
};

// Invoked after reset, before DMA register publication (which may fetch ERST).
// The adapter enables its already-remapped PCI source and bus mastering here.
struct RunGate {
    void* context;
    bool (*enable)(void*);
};

bool start(device::ControllerControl, const Capability&, const BootMemory&, ControllerStart&,
           RunGate);
}

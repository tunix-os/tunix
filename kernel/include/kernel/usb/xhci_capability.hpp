// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/drivers/handoff.hpp>

namespace kernel::usb::xhci {
struct Capability {
    uint32_t operation = 0, runtime = 0, doorbells = 0, extended = 0;
    uint16_t slots = 0, ports = 0, interrupters = 0, scratchpads = 0;
    uint16_t version = 0;
    uint16_t event_segments = 0; ///< Maximum number of ERST entries.
    bool address64 = false, context64 = false;
};

// Read-only admission over an already owned complete BAR. Does not grant DMA,
// touch ports or claim firmware ownership. Output remains empty on failure.
bool inspect(device::ControllerReader, Capability&);
}

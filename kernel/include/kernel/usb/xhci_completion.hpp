// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/usb/xhci_ring.hpp>

namespace kernel::usb::xhci {
/** A known pending transfer on a disconnected root port may be drained while
 * its device is retired. This is not successful completion and never authorizes
 * ring/page reuse: Disable Slot must still complete. Unknown pointers, event
 * data and foreign slot/endpoint identities remain containment conditions. */
constexpr bool disconnected_transfer(const Trb& event, unsigned slot, unsigned endpoint, bool owned,
                                     uint32_t port_status) {
    return owned && slot && endpoint && !(port_status & 1) && ((event.control >> 10) & 63) == 32 &&
           !(event.control & 4) && (event.control >> 24) == slot &&
           ((event.control >> 16) & 31) == endpoint;
}

// A doorbell already in flight can race Disable Slot. Endpoint Not Enabled is
// a slot/endpoint notification, not a completion of any submitted TRB. Accept
// it only after admission closes, and still require the Disable Slot command
// completion before releasing or reusing any transfer storage.
constexpr bool disabled_doorbell(const Trb& event, bool retiring, unsigned slot,
                                 unsigned endpoint) {
    return retiring && slot && endpoint && ((event.control >> 10) & 63) == 32 &&
           !(event.control & 4) && (event.control >> 24) == slot &&
           ((event.control >> 16) & 31) == endpoint && (event.status >> 24) == 12 &&
           !(event.status & 0xffffff) && !event.parameter;
}
}

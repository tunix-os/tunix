#pragma once
#include <kernel/usb/xhci_ring.hpp>
namespace kernel::usb::xhci {
// A doorbell already in flight can race Disable Slot. Endpoint Not Enabled is
// a slot/endpoint notification, not a completion of any submitted TRB. Accept
// it only after admission closes, and still require the Disable Slot command
// completion before releasing or reusing any transfer storage.
constexpr bool disabled_doorbell(const Trb& event, bool retiring, unsigned slot, unsigned endpoint) {
    return retiring && slot && endpoint && ((event.control >> 10) & 63) == 32 &&
           !(event.control & 4) && (event.control >> 24) == slot &&
           ((event.control >> 16) & 31) == endpoint && (event.status >> 24) == 12 &&
           !(event.status & 0xffffff) && !event.parameter;
}
}

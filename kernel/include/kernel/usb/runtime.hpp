#pragma once
#include <kernel/wait.hpp>
#include <kernel/usb/reports.hpp>

namespace kernel::usb::runtime {
// Internal kernel mediator only. The future service adapter must authenticate
// role/instance ownership before exposing these snapshots or report events.
// Producer runs in the controller worker, never its hard IRQ.
bool publish(unsigned index, const Description&, Handle&);
void withdraw(Handle);
bool report(Handle, const uint8_t*, size_t);
bool describe(Handle, Description&);
bool next_interface(unsigned& cursor, Description&);
bool next(Event&);
thread::WaitQueue& waiters();
bool pending(void*);
}

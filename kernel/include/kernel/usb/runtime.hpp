#pragma once
#include <kernel/wait.hpp>
#include <kernel/usb/reports.hpp>
#include <kernel/usb/outputs.hpp>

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
void discard_events();
long output_submit(uint64_t owner, const Output&, uint64_t& ticket);
bool output_take(unsigned first, unsigned end, Output&);
void output_complete(uint64_t ticket, long result);
bool output_collect(uint64_t owner, uint64_t ticket, long& result);
void output_retire(uint64_t owner);
thread::WaitQueue& waiters();
bool pending(void*);
}

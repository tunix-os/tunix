// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/wait.hpp>
#include <kernel/usb/reports.hpp>
#include <kernel/usb/outputs.hpp>

namespace kernel::usb::runtime {
// Internal mediator. The service adapter authenticates role and bound process
// before exposing inventory, events, LED requests or wait observations.
// Producer runs in the controller worker, never its hard IRQ.
bool publish_ps2(const Description&, Handle&);
bool publish_usb(OutputRoute route, const Description&, Handle&, uint64_t parent);
void withdraw(Handle);
bool report(Handle, const uint8_t*, size_t, bool ps2 = false);
bool describe(Handle, Description&);
bool next_interface(unsigned& cursor, Description&);
Fetch next(Event&, size_t capacity);
void release_event(Event&);
RetiredEvents discard_events();
uint64_t last_event_sequence();
void release_events(RetiredEvents);
long output_submit(uint64_t owner, Outputs::Slot&, uint64_t& ticket);
bool output_take(unsigned controller, Output&);
void output_complete(uint64_t ticket, long result);
bool output_collect(uint64_t owner, uint64_t ticket, long& result);
Outputs::Slot* output_retire(uint64_t owner);
/// The permanent physical report source shared by PS/2 and USB input.
sched::WakeSource& wake_source();
/// Observe before scanning. All producers publish their change before notification.
uint64_t sequence();
void notify_change();
thread::WaitQueue& waiters();
bool pending(void*);
}

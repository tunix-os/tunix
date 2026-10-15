#pragma once
#include <kernel/interrupts.hpp>

namespace kernel::thread {
struct Thread;
}

namespace kernel::user {
bool start();
void prepare_thread_entry(const thread::Thread& thread);
void finish_thread_leave();
// Permanent, coalesced maintenance notification; IRQ-safe, no task ownership.
// Call only after publishing the state that maintenance must observe.
void notify_maintenance();
void syscall(x86::InterruptFrame& frame);
bool fault(x86::InterruptFrame& frame);
void return_to_user(x86::InterruptFrame& frame); // IF clear, IRQ nesting unwound.
}

#pragma once
#include <kernel/interrupts.hpp>

namespace kernel::thread {
struct Thread;
}

namespace kernel::user {
bool start();
void prepare_thread_entry(const thread::Thread& thread);
void finish_thread_leave();
void syscall(x86::InterruptFrame& frame);
bool fault(x86::InterruptFrame& frame);
void return_to_user(x86::InterruptFrame& frame); // IF clear, IRQ nesting unwound.
}

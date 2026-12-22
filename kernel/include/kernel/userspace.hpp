// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/interrupts.hpp>

namespace kernel::thread {
struct Thread;
}

namespace kernel::vfs {
struct Files;
}

namespace kernel::user {
/// Borrow the running task's descriptor table for this syscall; kernel workers return null.
vfs::Files* current_files();
/// Caller-local allocation ceiling, including when the descriptor table is shared.
unsigned descriptor_limit(const vfs::Files&);
bool start();
void prepare_thread_entry(const thread::Thread& thread);
void finish_thread_leave();
// Transfer the user task creator reference only after off-stack retirement.
void retire_task(void* task);
void syscall(x86::InterruptFrame& frame);
bool fault(x86::InterruptFrame& frame);
void return_to_user(x86::InterruptFrame& frame); // IF clear, IRQ nesting unwound.
}

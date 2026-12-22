// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/irq_state.hpp>
#include <kernel/preempt.hpp>

namespace kernel::x86 {
IrqState irq_save() {
    uint64_t flags;
    asm volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return {flags};
}

// Restore only IF, preserving arithmetic flags owned by the current code.
// Restoring an enabled state is also a safe pending-reschedule checkpoint.
void irq_restore(IrqState state) {
    if (state.flags & (1ull << 9)) {
        asm volatile("sti" : : : "memory");
        preempt::checkpoint();
    } else
        asm volatile("cli" : : : "memory");
}

bool interrupts_enabled() {
    uint64_t flags;
    asm volatile("pushfq; popq %0" : "=r"(flags) : : "memory");
    return flags & (1ull << 9);
}
}

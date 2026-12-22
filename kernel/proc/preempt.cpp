// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/preempt.hpp>
#include <kernel/cpu.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/thread.hpp>
#include <kernel/debug.hpp>

namespace kernel::preempt {
void disable() {
    // IRQ masking makes nested interrupt users of the counter well-defined.
    const auto flags = x86::irq_save();
    auto& count = x86::current_cpu().preempt_count;
    if (count == UINT32_MAX)
        debug::panic("preempt", "nesting overflow");
    ++count;
    x86::irq_restore(flags);
}

void enable() {
    const auto flags = x86::irq_save();
    auto& count = x86::current_cpu().preempt_count;
    if (!count)
        debug::panic("preempt", "unbalanced enable");
    --count;
    x86::irq_restore(flags); // Outermost enable is a reschedule boundary.
}

unsigned depth() {
    unsigned count;
    asm volatile("movl %%gs:%c1,%0"
                 : "=r"(count)
                 : "i"(offsetof(x86::CpuLocal, preempt_count))
                 : "memory");
    return count;
}

bool pending() {
    uint8_t value;
    // A single GS-relative instruction cannot retain an old CPU pointer across
    // migration, and keeps the common IRQ-restore check free of CLI/STI pairs.
    asm volatile("movb %%gs:%c1,%0"
                 : "=q"(value)
                 : "i"(offsetof(x86::CpuLocal, need_resched))
                 : "memory");
    return value;
}

void request() {
    asm volatile("movb $1,%%gs:%c0" : : "i"(offsetof(x86::CpuLocal, need_resched)) : "memory");
}

// Blocking needs a running thread, enabled interrupts, and no atomic/IRQ
// or deferred-callback exclusion. Idle/boot stacks are not blocking contexts.
bool can_block() {
    const auto flags = x86::irq_save();
    const auto& cpu = x86::current_cpu();
    const bool result = (flags.flags & (1ull << 9)) && !cpu.preempt_count && !cpu.interrupt_depth &&
                        !cpu.draining_work && thread::current();
    x86::irq_restore(flags);
    return result;
}

// A pending request is consumed only at a safe scheduling boundary. Direct
// STI avoids recursing through irq_restore(), which calls this function.
void checkpoint() {
    if (!pending())
        return; // Normal lock/IRQ restore path does not reschedule.
    // Do not use irq_restore here: it calls us when restoring IF.
    const auto flags = x86::irq_save();
    auto& cpu = x86::current_cpu();
    const bool schedule = (flags.flags & (1ull << 9)) && pending() && !cpu.preempt_count &&
                          !cpu.interrupt_depth && thread::current();
    if (schedule)
        __atomic_store_n(&cpu.need_resched, false, __ATOMIC_RELAXED);
    if (flags.flags & (1ull << 9))
        asm volatile("sti" : : : "memory");
    if (schedule)
        thread::reschedule_if_needed();
}
}

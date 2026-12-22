// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/memory_lock.hpp>
#include <kernel/thread.hpp>
#include <kernel/debug.hpp>

namespace kernel::memory {

// A checkpoint may drop only internal memory exclusions. External locks,
// IRQ/deferred execution, IF-clear callers, and active VM slots forbid it.
void memory_checkpoint() {
    const auto flags = x86::irq_save();
    auto& cpu = x86::current_cpu();
    const auto pins = local_memory_pins();
    if (!(flags.flags & (1ull << 9)) || cpu.interrupt_depth || cpu.draining_work ||
        preempt::depth() != pins || vm_transaction_active() || !thread::current()) {
        x86::irq_restore(flags);
        return;
    }
    auto& count = cpu.memory_checkpoints;
    __atomic_store_n(&count, __atomic_load_n(&count, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    local_memory_pins() = 0;
    cpu.preempt_count = 0;
    // IRQ restore is the scheduling boundary. The thread may move to an AP.
    x86::irq_restore(flags);

    // Reacquire CPU-local state after resuming: the saved cpu reference may
    // belong to the old processor after an affinity handoff.
    const auto resumed = x86::irq_save();
    if (preempt::depth() || local_memory_pins())
        debug::panic("mm", "checkpoint resumed with foreign memory pins");
    local_memory_pins() = pins;
    x86::current_cpu().preempt_count = pins;
    x86::irq_restore(resumed);
}

uint64_t memory_checkpoints() {
    uint64_t total = 0;
    for (unsigned i = 0, count = smp::online_count(); i < count; ++i)
        total += __atomic_load_n(&x86::cpu_at({i}).memory_checkpoints, __ATOMIC_RELAXED);
    return total;
}
}

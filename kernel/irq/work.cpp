// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/preempt.hpp>
#include <kernel/thread.hpp>

namespace kernel::irq {
Submit defer(DeferredWork& work) {
    x86::IrqGuard guard;
    const auto result = x86::current_cpu().deferred.enqueue(work);
    if (result == Submit::queued)
        thread::wake_worker();
    return result;
}

// Once workers exist, only the owning worker consumes the queue. Bootstrap
// consumption instead pins the CPU so its retained local queue cannot move.
size_t drain_deferred(size_t budget) {
    if (thread::worker_started() && !thread::is_worker())
        return 0;
    const bool bootstrap = !thread::is_worker();
    if (bootstrap)
        preempt::disable();
    auto& cpu = x86::current_cpu();
    {
        x86::IrqGuard guard;
        if (cpu.interrupt_depth || cpu.draining_work) {
            if (bootstrap)
                preempt::enable();
            return 0;
        }
        thread::set_deferred(true);
    }
    size_t done = 0;
    while (done < budget) {
        DeferredWork* work;
        {
            x86::IrqGuard guard;
            work = cpu.deferred.take();
        }
        if (!work)
            break;

        // Execute outside IRQ exclusion. Deferred context may be preempted, but
        // the callback still cannot block, allocate, or issue synchronous RPCs.
        work->callback(work->context);
        {
            x86::IrqGuard guard;
            cpu.deferred.complete(*work);
        }
        ++done;
    }
    {
        x86::IrqGuard guard;
        thread::set_deferred(false);
    }
    if (bootstrap)
        preempt::enable();
    return done;
}
}

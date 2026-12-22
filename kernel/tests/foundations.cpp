// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu.hpp>
#include <kernel/irq_state.hpp>

namespace kernel::x86 {
namespace {
struct WorkProbe {
    irq::DeferredWork* work;
    unsigned calls;
    bool ok;
};

WorkProbe* active_probe;

void count_work(void* context) {
    auto& probe = *static_cast<WorkProbe*>(context);
    ++probe.calls;
    probe.ok &= current_cpu().interrupt_depth == 0 && current_cpu().draining_work;
    probe.ok &= irq::drain_deferred(1) == 0;
    if (probe.calls == 1)
        probe.ok &= irq::defer(*probe.work) == irq::Submit::queued;
}

void queue_from_interrupt(InterruptFrame&) {
    active_probe->ok &= current_cpu().interrupt_depth == 1;
    active_probe->ok &= irq::defer(*active_probe->work) == irq::Submit::queued;
    active_probe->ok &= irq::defer(*active_probe->work) == irq::Submit::coalesced;
    active_probe->ok &= irq::drain_deferred(1) == 0;
}
}

// Validate early CPU-local/IF state and deferred queue transitions before
// timer callbacks or background workers become independent consumers.
bool foundations_self_test() {
    if (&current_cpu() != &bootstrap_cpu() || bootstrap_cpu().self != &bootstrap_cpu() ||
        interrupts_enabled())
        return false;
    const auto outer = irq_save();
    const auto inner = irq_save();
    irq_restore(inner);
    if (interrupts_enabled())
        return false;
    irq_restore(outer);
    if (interrupts_enabled())
        return false;
    WorkProbe probe{nullptr, 0, true};
    irq::DeferredWork work(count_work, &probe);
    probe.work = &work;
    active_probe = &probe;
    if (!set_interrupt_handler(0xf0, queue_from_interrupt))
        return false;
    asm volatile("int $0xf0" : : : "memory");
    set_interrupt_handler(0xf0, nullptr);
    active_probe = nullptr;
    const bool first = irq::drain_deferred(0) == 0 && irq::drain_deferred(1) == 1 &&
                       probe.calls == 1 && bootstrap_cpu().deferred.pending() == 1;
    const bool second =
        irq::drain_deferred(1) == 1 && probe.calls == 2 && !bootstrap_cpu().deferred.pending();
    return first && second && probe.ok && !interrupts_enabled();
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/interactive_profile.hpp>
#include <kernel/timer.hpp>
#include <kernel/cpu.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/clock.hpp>
#include <kernel/apic.hpp>
#include <kernel/thread.hpp>
#include <kernel/smp.hpp>
#include <kernel/debug.hpp>

namespace kernel::timer {
namespace {

// One hardware event serves three deadlines: the first software timer,
// short-counter maintenance, and the scheduler's current timeslice.
void reprogram() {
    auto& cpu = x86::current_cpu();
    auto* first = cpu.timers.first();
    const auto maintenance = clock::maintenance_deadline();
    auto deadline = first && first->deadline < maintenance ? first->deadline : maintenance;
    if (thread::slice_deadline() < deadline)
        deadline = thread::slice_deadline();
    if (cpu.timer_programmed && cpu.timer_programmed_deadline == deadline) {
#if TUNIX_PERF_TESTS
        ++cpu.timer_reuses;
#endif
        return;
    }
    cpu.timer_programmed_deadline = deadline;
    cpu.timer_programmed = true;
#if TUNIX_PERF_TESTS
    ++cpu.timer_programs;
#endif
    if (deadline == UINT64_MAX) {
        clock::disarm_event();
        return;
    }
    clock::arm_event(deadline);
}

// Hard IRQ work is bounded to 32 expirations. Only single-waiter timeouts
// finish here. General timer callbacks run in the deferred worker.
void interrupt(x86::InterruptFrame&) {
#if TUNIX_PERF_TESTS
    const auto entered = clock::now();
#endif
    auto& cpu = x86::current_cpu();
    ++cpu.timer_interrupts;
    // Hardware consumed this one-shot, possibly before the requested absolute
    // deadline (countdown rounding or the 100-ms clamp). It must be rearmed even
    // if the software minimum did not change. This also handles stale IRQs.
    cpu.timer_programmed = false;
    (void)clock::reference_now(); // Service reference wrap even with TSC reads.
    const auto now = clock::now();
    thread::on_timer(now);
    for (unsigned budget = 0; budget < 32; ++budget) {
        auto* timer = cpu.timers.first();
        if (!timer || timer->deadline > now)
            break;
        cpu.timers.remove(*timer);
        const auto late = now - timer->deadline;
        if (late > cpu.timer_max_lateness)
            cpu.timer_max_lateness = late;
#if TUNIX_SCHED_WAKE_PROFILE
        timer->profile_irq = now;
        thread::interactive::latency(thread::interactive::expiry_irq, late);
#endif
        if (timer->delivery == Timer::Delivery::wait_timeout) {
            // Finish before the waiter can run on this CPU. A FIFO waiter
            // could otherwise spin in cancel() ahead of the worker it preempted.
            timer->callback(timer->context);
        } else {
            timer->queued = true;
            irq::defer(timer->work);
        }
    }
    reprogram(); // Remaining expired timers cause a prompt follow-up interrupt.
#if TUNIX_PERF_TESTS
    const auto duration = clock::now() - entered;
    if (duration > cpu.timer_handler_max_ns)
        cpu.timer_handler_max_ns = duration;
#endif
}
}

// Transfer queued ownership into running ownership under local IRQ masking.
// Cancellation may overlap the callback and must wait for execution to finish.
void Timer::deliver(void* pointer) {
    auto& timer = *static_cast<Timer*>(pointer);
    {
        x86::IrqGuard guard;
        timer.queued = false;
        if (timer.cancelled)
            return;
#if TUNIX_SCHED_WAKE_PROFILE
        thread::interactive::latency(thread::interactive::deferred_delivery,
                                     clock::now() - timer.profile_irq);
#endif
        timer.running = true;
    }
    timer.callback(timer.context);
    x86::IrqGuard guard;
    timer.running = false;
    if (timer.period && !timer.cancelled && !timer.queue) {
        const auto now = clock::now();

        // Periodic timers retain their original phase. Skip missed intervals
        // instead of invoking a burst of catch-up callbacks.
        const auto steps = now >= timer.deadline ? (now - timer.deadline) / timer.period + 1 : 1;
        if (steps && steps <= (UINT64_MAX - timer.deadline) / timer.period)
            arm(timer, timer.deadline + steps * timer.period, timer.period);
    }
}

// A timer remains bound to its owner CPU while queued or executing.
// Reprogram hardware only if the earliest software deadline changed.
bool arm(Timer& timer, uint64_t deadline, uint64_t period) {
    x86::IrqGuard guard;
    auto& cpu = x86::current_cpu();
    if (!timer.callback || (timer.owner != UINT32_MAX && timer.owner != cpu.id.value) ||
        timer.queued || (period && timer.delivery == Timer::Delivery::wait_timeout))
        return false;
    auto* old_first = cpu.timers.first();
    const auto old_deadline = old_first ? old_first->deadline : UINT64_MAX;
    if (timer.queue)
        cpu.timers.remove(timer);
    timer.deadline = deadline;
    if (!cpu.timers.insert(timer))
        return false;
    timer.owner = cpu.id.value;
    timer.period = period;
    timer.cancelled = false;
    if (cpu.timers.first() != old_first || cpu.timers.first()->deadline != old_deadline)
        reprogram();
    return true;
}

// Remove tree and deferred membership first, then report whether execution
// ownership is gone. A false return means the caller must retain the object.
bool cancel(Timer& timer) {
    x86::IrqGuard guard;
    auto& cpu = x86::current_cpu();
    if (timer.owner != UINT32_MAX && timer.owner != cpu.id.value)
        return false;
    const bool busy = timer.running || timer.work.executing();
    timer.cancelled = true;
    timer.period = 0;
    const bool earliest = cpu.timers.first() == &timer;
    if (timer.queue)
        cpu.timers.remove(timer);
    if (timer.queued) {
        cpu.deferred.remove(timer.work);
        timer.queued = false;
    }
    if (!busy)
        timer.owner = UINT32_MAX;
    if (earliest)
        reprogram();
    return !busy;
}

void ProcessTimer::start(uint64_t absolute_ns) {
    // Select and arm as a single local operation, even if the caller migrated
    // during preparation. No cross-CPU rendezvous is needed for a fresh arm.
    x86::IrqGuard guard;
    if (owner_ != UINT32_MAX || !arm(event_, absolute_ns))
        debug::panic("timer", "process timer armed before retirement");
    owner_ = x86::current_cpu().id.value;
}

void ProcessTimer::stop() {
    if (owner_ == UINT32_MAX)
        return;

    struct Request {
        Timer& event;
        bool done = false;
    } request{event_};

    // Absence from the deadline tree does not retire a claimed callback.
    // The caller has withdrawn its reload permission before this point.
    do {
        if (!smp::call(
                x86::CpuId{owner_},
                [](void* pointer) {
                    auto& request = *static_cast<Request*>(pointer);
                    request.done = cancel(request.event);
                },
                &request))
            debug::panic("timer", "process timer owner RPC unavailable");
        if (!request.done)
            thread::yield();
    } while (!request.done);
    owner_ = UINT32_MAX;
}

void refresh() {
    reprogram();
}

void initialize_local() {
    x86::current_cpu().handlers[apic::timer_vector] = interrupt;
    reprogram();
}

bool self_test() {
    unsigned calls = 0;
    Timer t([](void* p) { ++*static_cast<unsigned*>(p); }, &calls);
    const auto before = x86::current_cpu().timer_interrupts;
    if (!arm(t, clock::now() + 2000000))
        return false;
    x86::enable_interrupts();
    const auto end = clock::now() + 100000000;
    while (!calls && clock::now() < end) {
        irq::drain_deferred(8);
        x86::pause();
    }
    x86::disable_interrupts();
    if (calls != 1 || x86::current_cpu().timer_interrupts == before || !cancel(t))
        return false;
    if (!arm(t, clock::now() + 1000000) || !cancel(t))
        return false;
    x86::enable_interrupts();
    clock::delay(3000000);
    irq::drain_deferred(8);
    x86::disable_interrupts();
    if (calls != 1)
        return false;
    // Cancel after hard-IRQ expiry, before deferred execution.
    if (!arm(t, clock::now() + 1000000))
        return false;
    x86::enable_interrupts();
    clock::delay(3000000);
    x86::disable_interrupts();
    const bool queued = t.queued;
    if (!cancel(t))
        return false;
    irq::drain_deferred(8);
    if (!queued || calls != 1)
        return false;
    if (!arm(t, clock::now() + 1000000, 1000000))
        return false;
    x86::enable_interrupts();
    const auto periodic_limit = clock::now() + 100000000;
    while (calls < 4 && clock::now() < periodic_limit) {
        irq::drain_deferred(8);
        x86::pause();
    }
    x86::disable_interrupts();
    if (calls < 4 || !cancel(t))
        return false;
    // Repeated refresh must neither postpone an unchanged event nor suppress
    // rearming after the hardware's 100-ms clamp expires before this deadline.
    const auto prior = calls;
    const auto far_deadline = clock::now() + 130000000;
    if (!arm(t, far_deadline))
        return false;
    x86::enable_interrupts();
    const auto far_limit = far_deadline + 200000000;
    while (calls == prior && clock::now() < far_limit) {
        {
            x86::IrqGuard guard;
            refresh();
        }
        irq::drain_deferred(8);
        x86::pause();
    }
    x86::disable_interrupts();
    return calls == prior + 1 && clock::now() >= far_deadline && cancel(t);
}
}

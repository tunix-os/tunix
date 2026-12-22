// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <kernel/interval_timer_model.hpp>
#include <kernel/clock.hpp>
#include <kernel/smp.hpp>

namespace kernel::user {
namespace {
namespace model = kernel::interval_timer;

struct Control {
    thread::Mutex& lock;

    explicit Control(RealTimer& value) : lock(value.control) {
        if (!lock.lock())
            debug::panic("itimer", "control outside process context");
    }

    ~Control() {
        lock.unlock();
    }
};

uint64_t remaining(const RealTimer& value, uint64_t now) {
    // A due callback may be queued but not yet executed. Report a positive
    // minimum until it commits expiration, rather than claim it is disarmed.
    return !value.active ? 0 : value.deadline > now ? value.deadline - now : 1;
}

tunix_itimerval snapshot(RealTimer& value) {
    LockedIrq guard(value.state);
    return {model::public_time(value.interval), model::public_time(remaining(value, clock::now()))};
}

void disable(RealTimer& value) {
    LockedIrq guard(value.state);
    value.active = false;
    value.deadline = 0;
}

// The control mutex serializes callers. No spinlock spans an owner-CPU RPC or
// a yield: an executing callback must remain able to finish on that CPU.
void quiesce(RealTimer& value) {
    if (value.owner == UINT32_MAX)
        return;

    struct Request {
        timer::Timer* event;
        bool done = false;
    } request{&value.event};

    do {
        if (!smp::call(
                x86::CpuId{value.owner},
                [](void* pointer) {
                    auto& request = *static_cast<Request*>(pointer);
                    request.done = timer::cancel(*request.event);
                },
                &request))
            debug::panic("itimer", "owner cancellation RPC unavailable");
        if (!request.done)
            thread::yield();
    } while (!request.done);
    value.owner = UINT32_MAX;
}

long replace(Process& process, tunix_itimerval input, uintptr_t previous, uint32_t* seconds) {
    uint64_t delay, period;
    if (!model::duration(input.it_value, delay) || !model::duration(input.it_interval, period))
        return -TU_EINVAL;
    bool release = false;
    {
        auto& value = process.real_timer;
        Control control(value);
        if (value.retired || __atomic_load_n(&process.dying, __ATOMIC_ACQUIRE))
            return -TU_ESRCH;
        uint64_t deadline;
        if (!model::deadline(clock::now(), delay, deadline))
            return -TU_EINVAL;
        const auto old = snapshot(value);
        // Copy before withdrawing the old timer. A bad output pointer cannot
        // cancel/rearm it. The per-process gate never serializes other timers.
        if (previous && !copy_to(*process.space, previous, &old, sizeof(old)))
            return -TU_EFAULT;
        if (seconds) {
            LockedIrq guard(value.state);
            *seconds = model::alarm_seconds(remaining(value, clock::now()));
        }
        // Start the relative duration after user copies. Cancellation can wait
        // for an in-flight expiry; an already-generated SIGALRM remains pending.
        if (!model::deadline(clock::now(), delay, deadline))
            return -TU_EINVAL;
        disable(value);
        quiesce(value);
        {
            LockedIrq guard(value.state);
            value.interval = period;
            value.deadline = deadline;
            value.active = delay != 0;
        }
        if (delay) {
            if (!value.retained) {
                retain(process);
                value.retained = true;
            }
            value.owner = x86::current_cpu().id.value;

            struct Request {
                timer::Timer* event;
                uint64_t deadline;
            } request{&value.event, deadline};

            if (!smp::call(
                    x86::CpuId{value.owner},
                    [](void* pointer) {
                        auto& request = *static_cast<Request*>(pointer);
                        // Periodic reload is committed by our callback under state
                        // exclusion, not by a second independent timer period.
                        if (!timer::arm(*request.event, request.deadline))
                            debug::panic("itimer", "quiescent timer rejected");
                    },
                    &request))
                debug::panic("itimer", "owner arm RPC unavailable");
        } else if (value.retained) {
            value.retained = false;
            release = true;
        }
    }
    if (release)
        put(process);
    return 0;
}
}

void RealTimer::expire(void* pointer) {
    auto& process = *static_cast<Process*>(pointer);
    auto& value = process.real_timer;
    bool deliver = false;
    {
        LockedIrq guard(value.state);
        if (!value.active)
            return;
        if (__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE)) {
            value.active = false;
            value.deadline = 0;
            return;
        }
        const auto now = clock::now();
        if (now >= value.deadline) {
            deliver = true;
            value.deadline = model::next(value.deadline, value.interval, now);
            value.active = value.deadline != 0;
        }
        if (value.active && !timer::arm(value.event, value.deadline))
            debug::panic("itimer", "callback reload rejected");
    }
    // The control path retains the Process until this entire callback is
    // quiescent. Posting does not take a sleepable disposition/control gate.
    if (deliver)
        post_alarm(process);
}

void retire_interval_timer(Process& process) {
    bool release = false;
    {
        auto& value = process.real_timer;
        Control control(value);
        value.retired = true;
        disable(value);
        quiesce(value);
        if (value.retained) {
            value.retained = false;
            release = true;
        }
    }
    if (release)
        put(process);
}

long interval_timer(int operation, uint64_t selector, uintptr_t input, uintptr_t output) {
    auto& process = *current_task()->process;
    if (operation == TU_ALARM) {
        if (selector > UINT32_MAX)
            return -TU_EINVAL;
        uint32_t previous = 0;
        const auto error = replace(process, {{0, 0}, {int64_t(selector), 0}}, 0, &previous);
        return error ? error : previous;
    }
    if (selector)
        return selector <= 2 ? -TU_ENOTSUP : -TU_EINVAL;
    if (operation == TU_GETITIMER) {
        Control control(process.real_timer);
        const auto current = snapshot(process.real_timer);
        return copy_to(*process.space, output, &current, sizeof(current)) ? 0 : -TU_EFAULT;
    }
    tunix_itimerval replacement;
    if (!copy_from(*process.space, &replacement, input, sizeof(replacement)))
        return -TU_EFAULT;
    return replace(process, replacement, output, nullptr);
}
}

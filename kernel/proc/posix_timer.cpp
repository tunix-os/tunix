// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <kernel/clock.hpp>
#include <kernel/heap.hpp>
#include <kernel/interval_timer_model.hpp>
#include <kernel/posix_timer.hpp>
#include <kernel/smp.hpp>
#include <kernel/user_deadline.hpp>
#include <new>

namespace kernel::user {
struct CpuTimerClock {
    thread::Mutex start;
    task_resource::Ticket charge;
    CpuTimerWatch* watch = nullptr; ///< Cleared before its scheduler owner retires.
    thread::Thread* task = nullptr;
    process::Process* process = nullptr;
    ObjectIndex timers;
    ObjectNode probe;
    Process* limit_owner = nullptr; ///< Owns one clock reference until limit retirement.
    uint64_t soft_limit = UINT64_MAX, hard_limit = UINT64_MAX;
    uint64_t running = 0;
    uint64_t sampled_at = 0, sampled_budget = 0;
    uint64_t frozen = 0;
    unsigned references = 1, slope = 0;
    bool queued = false, preparing = false;
};

namespace {
struct Gate {
    thread::Mutex& lock;

    explicit Gate(thread::Mutex& lock) : lock(lock) {
        if (!lock.lock())
            debug::panic("posix-timer", "operation outside thread context");
    }

    ~Gate() {
        lock.unlock();
    }
};

struct PosixTimer {
    PosixTimer(Process& owner, uint64_t clock)
        : process(owner), clock(clock), event(expire, this) {}

    static void expire(void*);
    static bool recycle(void*, QueuedSignal*, tunix_siginfo_v2*);
    Process& process;
    const uint64_t clock;
    ObjectNode index, deadline_node; ///< CPU and absolute UTC queues are disjoint.
    CpuTimerClock* cpu_clock = nullptr;
    task_resource::Ticket charge;
    unsigned references = 1;
    thread::Mutex control;
    SpinLock state;
    timer::Timer event;
    uint64_t interval = 0, deadline = 0, wall_generation = 0;
    uint32_t event_cpu = UINT32_MAX;
    int outstanding = 0, last_overrun = 0;
    bool wall = false, deadline_linked = false, active = false;
    bool retired = false, notifies = false, callback = false;
    QueuedSignal* available = nullptr;
    QueuedSignal* withdrawal = nullptr; ///< Prepaid retirement event for libc's callback token.
};

// The wall index uses actual UTC deadlines. A clock step only visits timers
// whose deadlines have been reached; backward steps need no per-timer rearm.
SpinLock wall_lock; ///< Precedes PosixTimer::state when both are held.
ObjectIndex wall_deadlines;
thread::WaitQueue wall_changed;
thread::Mutex wall_start;
uint64_t wall_revision;
bool wall_running;

// Scheduling hooks take this lock only for owners with an armed CPU timer.
// CPU membership precedes a timer's state lock. Sampling only reads existing
// accounting publications and never waits on an owning-CPU RPC under the lock.
SpinLock cpu_lock;
ObjectIndex cpu_probes;
thread::WaitQueue cpu_changed;
thread::Mutex cpu_start;
uint64_t cpu_revision;
bool cpu_running;

constexpr uint64_t second_ns = 1000000000;

uint64_t limit_ns(uint64_t seconds) {
    return seconds > UINT64_MAX / second_ns ? UINT64_MAX : seconds * second_ns;
}

uint64_t limit_deadline(const CpuTimerClock& source) {
    return source.soft_limit < source.hard_limit ? source.soft_limit : source.hard_limit;
}

bool observing(const CpuTimerClock& source) {
    return source.timers.count() || limit_deadline(source) != UINT64_MAX;
}

void remove_probe(CpuTimerClock& source) {
    if (source.queued) {
        if (!cpu_probes.remove(source.probe))
            debug::panic("posix-timer", "lost CPU probe");
        source.queued = false;
    }
}

bool check_by(CpuTimerClock& source, uint64_t now) {
    if (source.queued && uint64_t(source.probe.key >> 64) <= now)
        return false;
    remove_probe(source);
    if (!cpu_probes.insert(source.probe,
                           (static_cast<unsigned __int128>(now) << 64) | uintptr_t(&source),
                           &source))
        debug::panic("posix-timer", "duplicate CPU probe");
    source.queued = true;
    return true;
}

uint64_t project_probe(uint64_t now, uint64_t budget, unsigned parallelism) {
    const auto estimate = budget / parallelism;
    const auto resolution = clock::resolution_ns();
    const auto delay = estimate > resolution ? estimate : resolution;
    return delay >= UINT64_MAX - now ? UINT64_MAX - 1 : now + delay;
}

void cpu_updated() {
    __atomic_add_fetch(&cpu_revision, uint64_t(1), __ATOMIC_RELEASE);
    cpu_changed.wake_one();
}

void park_empty(CpuTimerClock& source) {
    if (!observing(source) && !source.preparing) {
        if (source.watch)
            __atomic_store_n(&source.watch->armed, false, __ATOMIC_RELEASE);
        source.running = 0;
        source.slope = 0;
        remove_probe(source);
    }
}

CpuTimerClock* obtain_cpu_clock(thread::Thread* task, process::Process* process) {
    auto& slot = task ? thread::cpu_timer_watch(*task) : process::cpu_timer_watch(*process);
    {
        LockedIrq lock(cpu_lock);
        if (auto* source = slot.source) {
            ++source->references;
            return source;
        }
    }
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(CpuTimerClock)) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(CpuTimerClock), alignof(CpuTimerClock));
    if (!storage)
        return nullptr;
    auto* candidate = new (storage) CpuTimerClock;
    charge.commit();
    candidate->charge = static_cast<task_resource::Ticket&&>(charge);
    candidate->watch = &slot;
    candidate->task = task;
    candidate->process = process;
    CpuTimerClock* winner;
    {
        LockedIrq lock(cpu_lock);
        winner = slot.source;
        if (!winner) {
            __atomic_store_n(&slot.source, candidate, __ATOMIC_RELEASE);
            return candidate;
        }
        ++winner->references;
    }
    candidate->~CpuTimerClock();
    memory::deallocate(candidate);
    return winner;
}

void put_cpu_clock(CpuTimerClock* source) {
    if (!source)
        return;
    {
        LockedIrq lock(cpu_lock);
        if (--source->references)
            return;
        if (source->timers.count() || source->limit_owner || source->queued || source->preparing)
            debug::panic("posix-timer", "reclaim of armed CPU clock");
        if (source->watch)
            __atomic_store_n(&source->watch->source, nullptr, __ATOMIC_RELEASE);
    }
    source->~CpuTimerClock();
    memory::deallocate(source);
}

bool sample_cpu_clock(const CpuTimerClock& source, uint64_t now, uint64_t& used) {
    if (!source.watch) {
        used = source.frozen;
        return true;
    }
    return source.task ? thread::cpu_timer_sample(*source.task, now, used)
                       : process::cpu_timer_sample(*source.process, now, used);
}

void retain_timer(PosixTimer& value) {
    __atomic_add_fetch(&value.references, 1u, __ATOMIC_RELAXED);
}

void put_timer(PosixTimer* value) {
    if (!value || __atomic_sub_fetch(&value->references, 1u, __ATOMIC_ACQ_REL))
        return;
    auto& process = value->process;
    drop_prepared_signal(value->available);
    drop_prepared_signal(value->withdrawal);
    put_cpu_clock(value->cpu_clock);
    value->~PosixTimer();
    memory::deallocate(value);
    put(process);
}

struct TimerPin {
    PosixTimer* timer;

    ~TimerPin() {
        put_timer(timer);
    }
};

struct Notification {
    Process* process = nullptr;
    QueuedSignal* payload = nullptr;
    bool callback = false;
    int limit_signal = 0;

    void publish() {
        if (limit_signal) {
            post_signal(*process, limit_signal, {limit_signal, TU_SI_KERNEL, 0, 0, 0});
            put(*process);
        } else if (callback)
            publish_callback(*process, payload);
        else if (payload)
            publish_signal(*process, payload);
    }
};

void add_overrun(int& count, uint64_t elapsed) {
    count += elapsed > uint64_t(INT32_MAX - count) ? INT32_MAX - count : int(elapsed);
}

Notification expire_locked(PosixTimer& value, uint64_t now) {
    if (!value.active || now < value.deadline)
        return {};
    const uint64_t missed = value.interval ? (now - value.deadline) / value.interval : 0;
    value.deadline = interval_timer::next(value.deadline, value.interval, now);
    value.active = value.deadline != 0;
    if (!value.notifies)
        return {};
    if (!value.available) {
        add_overrun(value.outstanding, missed);
        add_overrun(value.outstanding, 1);
        return {};
    }
    value.outstanding = 0;
    add_overrun(value.outstanding, missed);
    retain_timer(value); // The queued record owns this pin until delivery or withdrawal.
    auto* entry = value.available;
    value.available = nullptr;
    // Order callback delivery before deletion's withdrawal marker. The
    // receiver drops its queue lock before the record calls the recycler.
    if (value.callback && try_publish_callback(value.process, entry, true))
        return {};
    return {&value.process, entry, value.callback};
}

void link_cpu(CpuTimerClock& source, PosixTimer& value) {
    const auto key = (static_cast<unsigned __int128>(value.deadline) << 64) | uintptr_t(&value);
    if (!source.timers.insert(value.deadline_node, key, &value))
        debug::panic("posix-timer", "duplicate CPU deadline");
    value.deadline_linked = true;
}

void unlink_cpu(CpuTimerClock& source, PosixTimer& value) {
    if (!value.deadline_linked)
        return;
    if (!source.timers.remove(value.deadline_node))
        debug::panic("posix-timer", "lost CPU deadline");
    value.deadline_linked = false;
}

bool process_cpu_probe(uint64_t& next, Notification& notification) {
    LockedIrq lock(cpu_lock);
    auto* probe = cpu_probes.lower_bound(0);
    if (!probe) {
        next = UINT64_MAX;
        return false;
    }
    const auto now = clock::now();
    next = uint64_t(probe->key >> 64);
    if (now < next)
        return false;
    auto& source = *static_cast<CpuTimerClock*>(probe->object);
    remove_probe(source);
    uint64_t used;
    if (!sample_cpu_clock(source, now, used)) {
        // A sibling may be publishing a new sample. Keep this retry out of
        // the interrupt handler and give the writer time to finish.
        check_by(source, now + 10000);
        return true;
    }

    // Hard-limit enforcement takes precedence over a simultaneous warning or
    // timer. Pin the process across signal posting outside CPU membership.
    const auto limit = limit_deadline(source);
    if (limit != UINT64_MAX && limit <= used) {
        notification.process = source.limit_owner;
        retain(*notification.process);
        if (source.hard_limit <= used && source.hard_limit != UINT64_MAX) {
            notification.limit_signal = TU_SIGKILL;
            source.soft_limit = source.hard_limit = UINT64_MAX;
        } else {
            notification.limit_signal = TU_SIGXCPU;
            // Keep the configured soft limit stable and skip missed warnings.
            source.soft_limit = used >= UINT64_MAX - second_ns ? UINT64_MAX : used + second_ns;
        }
    } else if (auto* first = source.timers.lower_bound(0);
               first && uint64_t(first->key >> 64) <= used) {
        // Bound work under membership exclusion to one expiration each turn.
        auto& value = *static_cast<PosixTimer*>(first->object);
        LockedIrq state(value.state);
        unlink_cpu(source, value);
        notification = expire_locked(value, used);
        if (value.active && source.watch)
            link_cpu(source, value);
        else
            value.active = false;
    }
    auto deadline = limit_deadline(source);
    if (const auto* first = source.timers.lower_bound(0); first && (first->key >> 64) < deadline)
        deadline = uint64_t(first->key >> 64);
    if (deadline != UINT64_MAX) {
        source.slope = unsigned(__builtin_popcountll(source.running));
        source.sampled_at = now;
        source.sampled_budget = deadline > used ? deadline - used : 0;
        if (deadline <= used) {
            check_by(source, now);
        } else if (source.slope) {
            // CPU time can grow by at most one nanosecond per active CPU per
            // nanosecond of wall time. A new runner advances this estimate.
            check_by(source, project_probe(now, source.sampled_budget, source.slope));
        }
    } else {
        park_empty(source);
    }
    return true;
}

// CPU membership and the process limit gate exclude expiry and reconfiguration.
CpuTimerClock* detach_cpu_limit(Process& process) {
    auto* source = process.cpu_limit_clock;
    if (source) {
        source->limit_owner = nullptr;
        source->soft_limit = source->hard_limit = UINT64_MAX;
        park_empty(*source);
        process.cpu_limit_clock = nullptr;
    }
    return source;
}

void cpu_worker(void*) {
    for (;;) {
        uint64_t revision = __atomic_load_n(&cpu_revision, __ATOMIC_ACQUIRE);
        uint64_t next;
        Notification notification;
        if (process_cpu_probe(next, notification)) {
            notification.publish();
            thread::reschedule_if_needed();
            continue;
        }
        cpu_changed.wait(
            [](void* context) {
                return __atomic_load_n(&cpu_revision, __ATOMIC_ACQUIRE) !=
                       *static_cast<uint64_t*>(context);
            },
            &revision, next);
    }
}

bool start_cpu_worker() {
    if (__atomic_load_n(&cpu_running, __ATOMIC_ACQUIRE))
        return true;
    Gate guard(cpu_start);
    if (__atomic_load_n(&cpu_running, __ATOMIC_RELAXED))
        return true;
    auto* worker = thread::create(cpu_worker, nullptr);
    if (!worker)
        return false;
    thread::release(*worker);
    __atomic_store_n(&cpu_running, true, __ATOMIC_RELEASE);
    return true;
}

void record_running(CpuTimerClock& source, bool running) {
    const uint64_t bit = UINT64_C(1) << x86::current_cpu().id.value;
    if (running)
        source.running |= bit;
    else
        source.running &= ~bit;
}

bool prepare_cpu_clock(CpuTimerClock& source) {
    {
        LockedIrq lock(cpu_lock);
        if (!source.watch)
            return false;
        source.preparing = true;
        if (__atomic_load_n(&source.watch->armed, __ATOMIC_RELAXED))
            return true;
        __atomic_store_n(&source.watch->armed, true, __ATOMIC_RELEASE);
        if (source.task && source.task == thread::current()) {
            // This thread cannot execute on another CPU, and this lock masks
            // interrupts through the initial publication.
            record_running(source, true);
            return true;
        }
    }
    // A dispatch already on-stack when the observer was enabled might have
    // missed publication. Take one ordered snapshot per owner CPU. Each RPC
    // serializes with that CPU's begin/end hooks, including a migrating task.
    for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
        if (!smp::call(
                x86::CpuId{cpu},
                [](void* pointer) {
                    auto& source = *static_cast<CpuTimerClock*>(pointer);
                    LockedIrq lock(cpu_lock);
                    if (!source.watch)
                        return;
                    const bool current = source.task ? thread::current() == source.task
                                                     : process::executing_here(*source.process);
                    record_running(source, current);
                },
                &source))
            debug::panic("posix-timer", "CPU timer admission RPC unavailable");
    }
    return true;
}

void unlink_wall(PosixTimer& value) {
    if (!value.deadline_linked)
        return;
    if (!wall_deadlines.remove(value.deadline_node))
        debug::panic("posix-timer", "missing UTC registration");
    value.deadline_linked = false;
}

void link_wall(PosixTimer& value) {
    const auto key = (static_cast<unsigned __int128>(value.deadline) << 64) | uintptr_t(&value);
    if (!wall_deadlines.insert(value.deadline_node, key, &value))
        debug::panic("posix-timer", "duplicate UTC registration");
    value.deadline_linked = true;
}

void wall_updated() {
    __atomic_add_fetch(&wall_revision, uint64_t(1), __ATOMIC_RELEASE);
    wall_changed.wake_one();
}

bool process_wall(uint64_t cutoff, uint64_t generation, bool clock_step) {
    Notification notification;
    bool expired = false;
    {
        LockedIrq wall(wall_lock);
        if (!clock_step && generation != clock::realtime_generation())
            return false;
        auto* first = wall_deadlines.lower_bound(0);
        while (first && uint64_t(first->key >> 64) <= cutoff) {
            auto& value = *static_cast<PosixTimer*>(first->object);
            if (clock_step && value.wall_generation == generation) {
                first = wall_deadlines.lower_bound(first->key + 1);
                continue; // A new arm belongs to the replacement clock anchor.
            }
            LockedIrq state(value.state);
            unlink_wall(value);
            notification = expire_locked(value, cutoff);
            if (value.active)
                link_wall(value);
            expired = true;
            break;
        }
    }
    notification.publish();
    return expired;
}

void wall_worker(void*) {
    for (;;) {
        uint64_t revision = __atomic_load_n(&wall_revision, __ATOMIC_ACQUIRE);
        clock::RealtimeSample sample;
        if (clock::realtime_sample(sample) && process_wall(sample.wall, sample.generation, false))
            continue;
        uint64_t deadline = UINT64_MAX;
        {
            LockedIrq guard(wall_lock);
            if (auto* first = wall_deadlines.lower_bound(0))
                deadline = uint64_t(first->key >> 64);
        }
        const auto changed = [](void* context) {
            return __atomic_load_n(&wall_revision, __ATOMIC_ACQUIRE) !=
                   *static_cast<uint64_t*>(context);
        };
        if (deadline == UINT64_MAX || wall_changed.wait_realtime(changed, &revision, deadline) ==
                                          thread::WaitResult::clock_unavailable)
            (void)wall_changed.wait(changed, &revision);
    }
}

bool start_wall_worker() {
    Gate guard(wall_start);
    if (wall_running)
        return true;
    auto* worker = thread::create(wall_worker, nullptr);
    if (!worker)
        return false;
    thread::release(*worker);
    wall_running = true;
    return true;
}

void stop_timer(PosixTimer& value, bool retire) {
    const auto disable = [&] {
        value.active = false;
        value.deadline = 0;
        value.retired = retire;
    };
    if (auto* source = value.cpu_clock) {
        bool wake;
        {
            LockedIrq membership(cpu_lock);
            LockedIrq state(value.state);
            unlink_cpu(*source, value);
            disable();
            const bool queued = source->queued;
            park_empty(*source);
            wake = queued && !source->queued;
        }
        if (wake)
            cpu_updated();
    } else if (value.wall) {
        LockedIrq wall(wall_lock);
        LockedIrq state(value.state);
        unlink_wall(value);
        disable();
    } else {
        LockedIrq state(value.state);
        disable();
    }
    if (value.wall)
        wall_updated();
    if (value.event_cpu == UINT32_MAX)
        return;

    struct Request {
        timer::Timer* event;
        bool stopped = false;
    } request{&value.event};

    do {
        if (!smp::call(
                x86::CpuId{value.event_cpu},
                [](void* pointer) {
                    auto& request = *static_cast<Request*>(pointer);
                    request.stopped = timer::cancel(*request.event);
                },
                &request))
            debug::panic("posix-timer", "timer cancellation RPC unavailable");
        if (!request.stopped)
            thread::yield();
    } while (!request.stopped);
    value.event_cpu = UINT32_MAX;
}

tunix_timespec convert(uint64_t ns) {
    return {int64_t(ns / 1000000000), int64_t(ns % 1000000000)};
}

bool snapshot(PosixTimer& value, tunix_itimerspec& result) {
    if (auto* source = value.cpu_clock) {
        for (;;) {
            {
                LockedIrq membership(cpu_lock);
                LockedIrq state(value.state);
                if (!value.active || !source->watch) {
                    result = {convert(value.interval), {}};
                    return true;
                }
                uint64_t now;
                if (sample_cpu_clock(*source, clock::now(), now)) {
                    const auto remaining = value.deadline > now ? value.deadline - now : 1;
                    result = {convert(value.interval), convert(remaining)};
                    return true;
                }
            }
            thread::yield();
        }
    }
    LockedIrq guard(value.state);
    uint64_t now = 0;
    if (value.active) {
        if (value.wall) {
            if (!clock::realtime(now))
                return false;
        } else
            now = clock::now();
    }
    const auto remaining = !value.active ? 0 : value.deadline > now ? value.deadline - now : 1;
    result = {convert(value.interval), convert(remaining)};
    return true;
}

long create_timer(Process& process, uint64_t clock, uintptr_t address, uintptr_t output) {
    struct ClockLease {
        Task* task = nullptr;

        ~ClockLease() {
            if (task)
                put_task(*task);
        }
    } lease;

    const bool wall_clock = clock == TU_CLOCK_MONOTONIC || clock == TU_CLOCK_REALTIME;
    auto* target = clock == TU_CLOCK_THREAD_CPUTIME ? current_task()->thread : nullptr;
    if (!wall_clock && !target && clock != TU_CLOCK_PROCESS_CPUTIME) {
        if (clock > INT32_MAX)
            return -TU_EINVAL;
        if (auto error = referenced_timer_clock(int32_t(clock), lease.task))
            return error;
        if (lease.task)
            target = lease.task->thread;
    }
    tunix_sigevent event{0, TU_SIGEV_SIGNAL, TU_SIGALRM};
    if (address && !copy_from(*process.space, &event, address, sizeof(event)))
        return -TU_EFAULT;
    const bool callback = event.notify == TU_SIGEV_THREAD;
    if (callback ? (event.signo || !callback_token(event.value))
                 : event.notify != TU_SIGEV_NONE && (event.notify != TU_SIGEV_SIGNAL ||
                                                     event.signo < 1 || event.signo > TU_SIGRTMAX))
        return -TU_EINVAL;
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(PosixTimer)) != task_resource::Error::none)
        return -TU_EAGAIN;
    auto* storage = memory::allocate(sizeof(PosixTimer), alignof(PosixTimer));
    if (!storage)
        return -TU_ENOMEM;
    auto* value = new (storage) PosixTimer(process, clock);
    retain(process);
    charge.commit();
    value->charge = static_cast<task_resource::Ticket&&>(charge);
    TimerPin pin{value};
    if (!wall_clock) {
        value->cpu_clock = obtain_cpu_clock(target, target ? nullptr : process.kernel_owner);
        if (!value->cpu_clock)
            return -TU_EAGAIN;
    }
    uint64_t id;
    {
        Gate publication(process.timer_gate);
        if (__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE))
            return -TU_ESRCH;
        if (process.next_timer == UINT64_MAX)
            return -TU_EOVERFLOW;
        id = process.next_timer++;
    }
    if (event.notify != TU_SIGEV_NONE) {
        const tunix_siginfo_v2 info{{event.signo, -2, 0, 0, {address ? event.value : id}}, 0, 0};
        value->available =
            callback ? prepare_callback(process, event.value) : prepare_signal(process, info);
        if (!value->available)
            return -TU_EAGAIN;
        if (callback && !(value->withdrawal = prepare_callback(process, event.value)))
            return -TU_EAGAIN;
        value->notifies = true;
        value->callback = callback;
        set_signal_recycler(*value->available, PosixTimer::recycle, value);
    }
    if (!copy_to(*process.space, output, &id, sizeof(id)))
        return -TU_EFAULT;
    {
        Gate publication(process.timer_gate);
        if (!process.timers.insert(value->index, id, value))
            debug::panic("posix-timer", "timer identity reused");
    }
    pin.timer = nullptr; // The process index owns the first reference.
    return 0;
}

long set_timer(PosixTimer& value, uintptr_t flags, uintptr_t input, uintptr_t output) {
    if (flags & ~uintptr_t(TU_TIMER_ABSTIME))
        return -TU_EINVAL;
    auto& space = *value.process.space;
    tunix_itimerspec requested;
    if (!copy_from(space, &requested, input, sizeof(requested)))
        return -TU_EFAULT;
    uint64_t period, spec;
    if (!wait_deadline(requested.it_interval, 0, true, period) ||
        !wait_deadline(requested.it_value, 0, true, spec))
        return -TU_EINVAL;
    const bool absolute = flags & TU_TIMER_ABSTIME;
    const bool wall = spec && absolute && value.clock == TU_CLOCK_REALTIME;
    uint64_t deadline = spec;
    if (wall) {
        uint64_t now;
        if (!clock::realtime(now))
            return -TU_EIO;
        if (!start_wall_worker())
            return -TU_EAGAIN;
    }
    if (output) {
        tunix_itimerspec previous;
        if (!snapshot(value, previous))
            return -TU_EIO;
        if (!copy_to(space, output, &previous, sizeof(previous)))
            return -TU_EFAULT;
    }
    if (auto* source = value.cpu_clock) {
        if (!spec) {
            stop_timer(value, false);
            LockedIrq state(value.state);
            value.interval = period;
            return 0;
        }
        if (!start_cpu_worker())
            return -TU_EAGAIN;
        Gate arm(source->start);
        if (!absolute) {
            uint64_t used;
            for (;;) {
                {
                    LockedIrq membership(cpu_lock);
                    if (!source->watch)
                        return -TU_ESRCH;
                    if (sample_cpu_clock(*source, clock::now(), used))
                        break;
                }
                thread::yield();
            }
            if (!wait_deadline(requested.it_value, used, false, deadline))
                return -TU_EINVAL;
        }
        if (!prepare_cpu_clock(*source))
            return -TU_ESRCH;
        bool wake;
        {
            LockedIrq membership(cpu_lock);
            source->preparing = false;
            if (!source->watch)
                return -TU_ESRCH;
            LockedIrq state(value.state);
            unlink_cpu(*source, value);
            value.active = true;
            value.deadline = deadline;
            value.interval = period;
            link_cpu(*source, value);
            source->sampled_budget = 0; // Resample the new first deadline before projecting it.
            wake = check_by(*source, clock::now());
        }
        if (wake)
            cpu_updated();
        return 0;
    }
    if (spec && !absolute && !wait_deadline(requested.it_value, clock::now(), false, deadline))
        return -TU_EINVAL;
    stop_timer(value, false);
    const auto activate = [&] {
        value.interval = period;
        value.deadline = deadline;
        value.active = spec != 0;
        value.wall = wall;
    };
    if (wall) {
        {
            LockedIrq membership(wall_lock);
            LockedIrq state(value.state);
            activate();
            value.wall_generation = clock::realtime_generation();
            link_wall(value);
        }
        wall_updated();
        return 0;
    }
    {
        LockedIrq state(value.state);
        activate();
    }
    if (spec) {
        value.event_cpu = x86::current_cpu().id.value;

        struct Request {
            timer::Timer* event;
            uint64_t deadline;
        } request{&value.event, deadline};

        if (!smp::call(
                x86::CpuId{value.event_cpu},
                [](void* pointer) {
                    auto& request = *static_cast<Request*>(pointer);
                    if (!timer::arm(*request.event, request.deadline))
                        debug::panic("posix-timer", "quiescent arm rejected");
                },
                &request))
            debug::panic("posix-timer", "timer arm RPC unavailable");
    }
    return 0;
}

void PosixTimer::expire(void* pointer) {
    auto& value = *static_cast<PosixTimer*>(pointer);
    Notification notification;
    {
        LockedIrq state(value.state);
        notification = expire_locked(value, clock::now());
        if (value.active && !timer::arm(value.event, value.deadline))
            debug::panic("posix-timer", "periodic arm rejected");
    }
    notification.publish();
}

bool PosixTimer::recycle(void* pointer, QueuedSignal* entry, tunix_siginfo_v2* delivered) {
    auto& value = *static_cast<PosixTimer*>(pointer);
    bool keep;
    {
        LockedIrq state(value.state);
        if (delivered)
            delivered->overrun = value.last_overrun = value.outstanding;
        keep = !value.retired;
        if (keep)
            value.available = entry;
    }
    put_timer(&value);
    return keep;
}
}

long set_cpu_limit(Process& process, tunix_rlimit limit, bool inherited) {
    if (limit.current > limit.maximum)
        return -TU_EINVAL;
    Gate control(process.cpu_limit_gate);
    tunix_rlimit previous;
    {
        LockedIrq authority(process.authority_lock);
        previous = process.resource_limits.cpu;
        if (!inherited && limit.maximum > previous.maximum &&
            (process.credentials.user.effective || confinement::active(process)))
            return -TU_EPERM;
    }
    if (!inherited && limit.current == previous.current && limit.maximum == previous.maximum)
        return 0;

    const auto soft = limit_ns(limit.current), hard = limit_ns(limit.maximum);
    if (soft == UINT64_MAX) {
        CpuTimerClock* retired;
        {
            LockedIrq membership(cpu_lock);
            LockedIrq authority(process.authority_lock);
            if (!inherited && limit.maximum > previous.maximum &&
                (process.credentials.user.effective || confinement::active(process)))
                return -TU_EPERM;
            process.resource_limits.cpu = limit;
            retired = detach_cpu_limit(process);
        }
        put_cpu_clock(retired);
        return 0;
    }

    auto* source = process.cpu_limit_clock;
    const bool first = !source;
    if (first) {
        if (!start_cpu_worker())
            return -TU_ENOMEM;
        source = obtain_cpu_clock(nullptr, process.kernel_owner);
        if (!source)
            return -TU_ENOMEM;
    }
    bool wake = false, refused = false;
    {
        Gate start(source->start);
        // An unpublished fork child has no execution to snapshot. Its first
        // dispatch will project the inherited limit from zero CPU time.
        if (first && !inherited && !prepare_cpu_clock(*source))
            debug::panic("cpu-limit", "current process lost its CPU clock");
        LockedIrq membership(cpu_lock);
        LockedIrq authority(process.authority_lock);
        source->preparing = false;
        // Preparation may sleep. Check authority again at publication.
        if (!inherited && limit.maximum > previous.maximum &&
            (process.credentials.user.effective || confinement::active(process))) {
            refused = true;
            park_empty(*source);
        } else {
            process.resource_limits.cpu = limit;
            if (first || limit.current != previous.current)
                source->soft_limit = soft;
            source->hard_limit = hard;
            source->limit_owner = &process;
            process.cpu_limit_clock = source;
            if (inherited) {
                source->sampled_budget = soft;
                __atomic_store_n(&source->watch->armed, true, __ATOMIC_RELEASE);
            } else {
                source->sampled_budget = 0;
                wake = check_by(*source, clock::now());
            }
        }
    }
    if (refused) {
        if (first)
            put_cpu_clock(source);
        return -TU_EPERM;
    }
    if (wake)
        cpu_updated();
    return 0;
}

void retire_cpu_limit(Process& process) {
    if (!process.cpu_limit_clock)
        return; // No task can be setting a limit during final retirement.
    Gate gate(process.cpu_limit_gate);
    CpuTimerClock* source;
    {
        LockedIrq membership(cpu_lock);
        source = detach_cpu_limit(process);
    }
    put_cpu_clock(source);
}

void cpu_timer_execution(CpuTimerWatch& watch, bool running) {
    bool wake = false;
    {
        LockedIrq lock(cpu_lock);
        if (!__atomic_load_n(&watch.armed, __ATOMIC_RELAXED))
            return;
        auto& source = *watch.source;
        const auto previous = source.running;
        record_running(source, running);
        if (!observing(source) || previous == source.running)
            return;
        if (running) {
            const auto active = unsigned(__builtin_popcountll(source.running));
            if (!source.queued) {
                // The last probe sampled this owner while asleep. Reuse that
                // frozen remainder so the worker won't preempt every resume.
                source.slope = active;
                source.sampled_at = clock::now();
                wake = check_by(source,
                                project_probe(source.sampled_at, source.sampled_budget, active));
            } else if (active > source.slope && source.sampled_budget) {
                // Conservatively count the higher concurrency from the last
                // sample. An immediate probe here could repeatedly displace
                // the runner whose resumption caused the wake.
                source.slope = active;
                const auto earlier =
                    project_probe(source.sampled_at, source.sampled_budget, active);
                const auto now = clock::now();
                wake = check_by(source, earlier > now ? earlier : now);
            }
        }
    }
    if (wake)
        cpu_updated();
}

void retire_cpu_timer_watch(CpuTimerWatch& watch) {
    if (!__atomic_load_n(&watch.source, __ATOMIC_ACQUIRE))
        return;
    bool wake = false;
    {
        LockedIrq lock(cpu_lock);
        if (auto* source = watch.source) {
            const auto now = clock::now();
            if (!sample_cpu_clock(*source, now, source->frozen))
                debug::panic("posix-timer", "retired CPU clock publication unstable");
            wake = source->queued;
            remove_probe(*source);
            source->watch = nullptr;
            source->task = nullptr;
            source->running = 0;
            if (const auto* first = source->timers.lower_bound(0);
                first && uint64_t(first->key >> 64) <= source->frozen)
                wake = check_by(*source, now);
            __atomic_store_n(&watch.armed, false, __ATOMIC_RELEASE);
            __atomic_store_n(&watch.source, nullptr, __ATOMIC_RELEASE);
        }
    }
    if (wake)
        cpu_updated();
}

void recheck_realtime_timers(uint64_t generation, bool previous_valid, uint64_t previous,
                             uint64_t replacement) {
    const auto cutoff = previous_valid && previous > replacement ? previous : replacement;
    while (process_wall(cutoff, generation, true)) {
    }
    wall_updated();
}

void retire_posix_timers(Process& process) {
    for (;;) {
        PosixTimer* value;
        {
            Gate gate(process.timer_gate);
            auto* node = process.timers.lower_bound(1);
            if (!node)
                break;
            value = static_cast<PosixTimer*>(node->object);
            process.timers.remove(*node);
        }
        {
            Gate gate(value->control);
            stop_timer(*value, true);
        }
        put_timer(value);
    }
}

long posix_timer(int operation, uint64_t selector, uintptr_t argument, uintptr_t input,
                 uintptr_t output) {
    auto& process = *current_task()->process;
    if (operation == TU_TIMER_CREATE)
        return create_timer(process, selector, input, output);
    PosixTimer* value;
    {
        Gate gate(process.timer_gate);
        auto* node = process.timers.find(selector);
        if (!node)
            return -TU_EINVAL;
        value = static_cast<PosixTimer*>(node->object);
        if (operation == TU_TIMER_DELETE)
            process.timers.remove(*node);
        else
            retain_timer(*value);
    }
    TimerPin pin{value};
    Gate gate(value->control);
    if (value->retired)
        return -TU_EINVAL;
    switch (operation) {
    case TU_TIMER_DELETE:
        stop_timer(*value, true);
        if (auto* withdrawal = value->withdrawal) {
            value->withdrawal = nullptr;
            publish_callback(process, withdrawal, false);
        }
        return 0;
    case TU_TIMER_GET: {
        tunix_itimerspec current;
        if (!snapshot(*value, current))
            return -TU_EIO;
        return copy_to(*process.space, output, &current, sizeof(current)) ? 0 : -TU_EFAULT;
    }
    case TU_TIMER_SET:
        return set_timer(*value, argument, input, output);
    case TU_TIMER_OVERRUN: {
        LockedIrq guard(value->state);
        return value->last_overrun;
    }
    default:
        return -TU_EINVAL;
    }
}
}

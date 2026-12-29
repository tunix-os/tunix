// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Shared native and Linux x86-64 event descriptors. See Linux fs/signalfd.c and fs/timerfd.c.
// Pending signals, deadlines and polling all remain native Tunix objects.
#include "event_files.hpp"
#include <tunix/event_files.h>
#include "user_internal.hpp"
#include <kernel/heap.hpp>
#include <kernel/clock.hpp>
#include <kernel/interval_timer_model.hpp>
#include <kernel/user_deadline.hpp>
#include <new>

namespace kernel::user::event_files {
namespace {
constexpr unsigned accepted_flags = TU_O_NONBLOCK | TU_O_CLOEXEC;

struct Description {
    task_resource::Ticket charge;
    ipc::PollSource changes;

    static void stat(vfs::File& f, tunix_stat& out) {
        out.st_mode = 0600;
        out.st_nlink = 1;
        out.st_ino = static_cast<Description*>(f.context)->charge.identity();
    }

    static void close(vfs::File& f) {
        static_cast<Description*>(f.context)->changes.notify();
    }
};

struct Pin {
    vfs::File* file = nullptr;

    long acquire(int fd, const vfs::Operations& ops) {
        if (auto error = vfs::get(*current_files(), fd, TU_RIGHT_IOCTL, file))
            return error;
        return file->operations == &ops ? 0 : -TU_EINVAL;
    }

    ~Pin() {
        vfs::put(file);
    }
};

// Publish only a complete, charged description. In particular these are
// process facilities, not transferable service or physical-device handles.
template <class State, class Argument>
long publish(const vfs::Operations& operations, unsigned flags, Argument argument) {
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(State) + sizeof(vfs::File)) != task_resource::Error::none)
        return -TU_ENOMEM;
    auto* state = memory::allocate(sizeof(State), alignof(State));
    if (!state)
        return -TU_ENOMEM;
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage) {
        memory::deallocate(state);
        return -TU_ENOMEM;
    }
    auto* owner = new (state) State(argument);
    charge.commit();
    owner->charge = static_cast<task_resource::Ticket&&>(charge);
    auto* file = new (storage) vfs::File{};
    file->flags = TU_O_RDWR | (flags & TU_O_NONBLOCK);
    file->context = static_cast<Description*>(owner);
    file->operations = &operations;
    auto fd = vfs::install_reference(*current_files(), *file, flags & TU_O_CLOEXEC,
                                     TU_RIGHT_READ | TU_RIGHT_STAT | TU_RIGHT_SETFL |
                                         TU_RIGHT_POLL | TU_RIGHT_IOCTL);
    vfs::put(file);
    return fd;
}

// Register before the second probe. A notification asks for a recheck and
// never consumes another reader's record. No wait predicate takes a task,
// timer or source lock.
template <class Probe>
long read_or_wait(vfs::File& file, Probe probe, ipc::PollSource* signals = nullptr) {
    long result = probe();
    if (result != -TU_EAGAIN || (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK))
        return result;
    auto& changes = static_cast<Description*>(file.context)->changes;
    ipc::PollWait event;
    ipc::PollLink state{.waiter = &event}, signal{.waiter = &event};
    changes.subscribe(state);
    if (signals)
        signals->subscribe(signal);
    for (;;) {
        __atomic_store_n(&event.pending, false, __ATOMIC_RELEASE);
        result = file.closing() ? -TU_EBADF : probe();
        if (result != -TU_EAGAIN)
            break;
        InterruptWait registration(event.queue);
        auto ready = [](void* context) {
            return __atomic_load_n(&static_cast<ipc::PollWait*>(context)->pending,
                                   __ATOMIC_ACQUIRE);
        };
        auto waited = event.queue.wait(ready, &event, UINT64_MAX, true);
        if (waited != thread::WaitResult::ready) {
            result = waited == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EINVAL;
            break;
        }
    }
    if (signals)
        signals->unsubscribe(signal);
    changes.unsubscribe(state);
    return result;
}

struct Signal : Description {
    explicit Signal(uint64_t selected) : mask(selected) {}

    uint64_t mask;

    static Signal& from(vfs::File& file) {
        return *static_cast<Signal*>(static_cast<Description*>(file.context));
    }

    uint64_t selected() const {
        return __atomic_load_n(&mask, __ATOMIC_ACQUIRE);
    }

    static ipc::PollSource* source(vfs::File&) {
        // A fork child sees its own pending set through the inherited FD.
        // The shared file stores a mask, never a pointer into its creator.
        auto& process = *current_task()->process;
        LockedIrq lock(process.tasks_lock);
        process.signal_observed = true;
        return &process.signal_events;
    }

    static unsigned ready(vfs::File& file) {
        auto& task = *current_task();
        LockedIrq lock(task.process->tasks_lock);
        return ((task.pending | task.process->pending) & from(file).selected()) ? TU_POLLIN : 0;
    }

    // uapi/linux/signalfd.h. Unused union fields must be zero for every entry.
    struct Record {
        uint32_t signo;
        int32_t error, code;
        uint32_t pid, uid;
        int32_t fd;
        uint32_t tid, band, overrun, trap;
        int32_t status, integer;
        uint64_t value, user, system, address;
        uint8_t reserved[48];
    };

    static_assert(sizeof(Record) == 128 && offsetof(Record, value) == 48);

    static long read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
        if (bytes < sizeof(Record))
            return -TU_EINVAL;
        auto& self = from(file);
        tunix_siginfo_v2 info{};
        auto probe = [&]() -> long {
            return take_pending_signal(self.selected(), info) ? 0 : -TU_EAGAIN;
        };
        if (auto error = read_or_wait(file, probe, source(file)))
            return error;
        size_t total = 0;
        do {
            Record record{};
            record.signo = info.base.signo;
            record.code = info.base.code;
            record.pid = info.base.pid;
            record.uid = info.uid;
            if (record.code == -1) { // SI_QUEUE
                record.value = info.base.address;
                record.integer = int32_t(record.value);
            } else if (record.signo == TU_SIGCHLD) {
                record.status = info.base.status;
            }
            if (!transfer.out(transfer.context, total, &record, sizeof(record)))
                return total ? long(total) : -TU_EFAULT;
            total += sizeof(record);
        } while (bytes - total >= sizeof(Record) && !probe());
        return long(total);
    }
};

const vfs::Operations signals{
    .read = Signal::read,
    .write = nullptr,
    .ioctl = nullptr,
    .release =
        [](vfs::File& file) {
            auto& self = Signal::from(file);
            self.~Signal();
            memory::deallocate(&self);
        },
    .ready = Signal::ready,
    .source = Signal::source,
    .stat = Description::stat,
    .close_last = Description::close,
    .read_empty = true,
};
}

long signal_file(int fd, uintptr_t address, size_t bytes, unsigned flags) {
    uint64_t mask;
    if (bytes != sizeof(mask) || (flags & ~accepted_flags))
        return -TU_EINVAL;
    if (!copy_from(*current_task()->process->space, &mask, address, sizeof(mask)))
        return -TU_EFAULT;
    mask &= ~((1ull << (TU_SIGKILL - 1)) | (1ull << (TU_SIGSTOP - 1)));
    if (fd == -1)
        return publish<Signal>(signals, flags, mask);
    Pin pin;
    if (auto error = pin.acquire(fd, signals))
        return error;
    auto& self = Signal::from(*pin.file);
    __atomic_store_n(&self.mask, mask, __ATOMIC_RELEASE);
    self.changes.notify();
    Signal::source(*pin.file)->notify();
    return fd;
}

namespace {
constexpr unsigned absolute = TU_TFD_ABSTIME, cancel_on_set = TU_TFD_CANCEL_ON_SET;
constexpr uint64_t second = interval_timer::second;

tunix_timespec duration(uint64_t ns) {
    return {int64_t(ns / second), int64_t(ns % second)};
}

struct Control {
    thread::Mutex& mutex;

    explicit Control(thread::Mutex& m) : mutex(m) {
        if (!mutex.lock())
            debug::panic("timerfd", "control outside thread context");
    }

    ~Control() {
        mutex.unlock();
    }
};

struct Timer;
SpinLock wall_lock;
Timer* wall_timers;

// Monotonic timers, including relative CLOCK_REALTIME, never enter the
// wall-clock list. Only settime, read, the step pass and release can change
// a deadline. The deferred event only publishes an edge.
struct Timer : Description {
    explicit Timer(bool realtime) : realtime(realtime), event(expire, this) {}

    const bool realtime;
    timer::ProcessTimer event;
    thread::Mutex control;
    uint64_t deadline = 0, period = 0; // ns in the selected time domain.
    uint64_t generation = 0, observed = 0;
    bool wall = false, cancel = false, canceled = false;
    bool pending = false;
    unsigned refs = 1;
    Timer* next = nullptr;
    Timer** previous = nullptr;

    static Timer& from(vfs::File& file) {
        return *static_cast<Timer*>(static_cast<Description*>(file.context));
    }

    void drop() {
        if (!__atomic_sub_fetch(&refs, 1u, __ATOMIC_ACQ_REL)) {
            this->~Timer();
            memory::deallocate(this);
        }
    }

    // Membership and pins alone use wall_lock. The step pass never holds it
    // while acquiring control, notifying peers or waiting for another CPU.
    void link() {
        previous = &wall_timers;
        next = wall_timers;
        if (next)
            next->previous = &next;
        wall_timers = this;
    }

    void unlink() {
        *previous = next;
        if (next)
            next->previous = previous;
        previous = nullptr;
    }

    void disarm() {
        if (wall) {
            LockedIrq lock(wall_lock);
            if (previous)
                unlink();
        }
        event.stop();
        deadline = 0;
        observed = 0;
        wall = false;
        __atomic_store_n(&pending, false, __ATOMIC_RELEASE);
    }

    bool signaled() const {
        return __atomic_load_n(&pending, __ATOMIC_ACQUIRE);
    }

    static void expire(void* context) {
        auto& self = *static_cast<Timer*>(context);
        if (!__atomic_exchange_n(&self.pending, true, __ATOMIC_RELEASE))
            self.changes.notify();
    }

    // Install membership before taking the sample. A concurrent step must
    // either visit this timer or precede the new generation we observe.
    void arm() {
        if (!deadline)
            return;
        uint64_t now = clock::now(), when = deadline;
        if (wall) {
            {
                LockedIrq lock(wall_lock);
                if (!previous)
                    link();
            }
            clock::RealtimeSample sample;
            if (!clock::realtime_sample(sample)) {
                canceled = true;
                expire(this);
                return;
            }
            generation = sample.generation;
            now = sample.wall;
            if (deadline > now) {
                const auto delay = deadline - now;
                when = delay > UINT64_MAX - 1 - sample.monotonic ? UINT64_MAX - 1
                                                                 : sample.monotonic + delay;
            }
        }
        if (observed >= deadline || now >= deadline)
            expire(this);
        else
            event.start(when);
    }

    uint64_t time() const {
        if (!wall)
            return clock::now();
        uint64_t now;
        return clock::realtime(now) && now > observed ? now : observed;
    }

    tunix_itimerspec snapshot() const {
        auto now = time();
        auto next = deadline;
        if (next && next <= now)
            next = interval_timer::next(next, period, now);
        return {duration(period), duration(next ? next - now : 0)};
    }

    void step(uint64_t epoch, uint64_t cutoff) {
        Control lock(control);
        if (!wall || generation == epoch)
            return; // Concurrent disarm, close or arm at the new epoch.
        event.stop();
        if (cancel) {
            disarm();
            canceled = true;
            expire(this);
            return;
        }
        // An already elapsed deadline survives a backwards clock step.
        if (cutoff >= deadline && cutoff > observed)
            observed = cutoff;
        __atomic_store_n(&pending, false, __ATOMIC_RELEASE);
        arm();
    }

    long consume(uint64_t& ticks) {
        Control lock(control);
        if (canceled) {
            disarm();
            canceled = false;
            return -TU_ECANCELED;
        }
        auto now = time();
        if (!deadline || (now < deadline && !signaled()))
            return -TU_EAGAIN;
        // Like Linux, leave the periodic timer dormant until its reader
        // catches up. No deferred work proportional to the missed ticks.
        event.stop();
        if (now < deadline)
            now = deadline;
        ticks = period ? (now - deadline) / period + 1 : 1;
        deadline = interval_timer::next(deadline, period, now);
        if (deadline) {
            observed = 0;
            __atomic_store_n(&pending, false, __ATOMIC_RELEASE);
            arm();
        } else {
            disarm();
        }
        return 0;
    }
};

const vfs::Operations timers{
    .read = [](vfs::File& file, vfs::Transfer& transfer, size_t bytes) -> long {
        if (bytes < sizeof(uint64_t))
            return -TU_EINVAL;
        auto& self = Timer::from(file);
        uint64_t ticks;
        if (auto error = read_or_wait(file, [&] { return self.consume(ticks); }))
            return error;
        return transfer.out(transfer.context, 0, &ticks, sizeof(ticks)) ? long(sizeof(ticks))
                                                                        : -TU_EFAULT;
    },
    .write = nullptr,
    .ioctl = nullptr,
    .release =
        [](vfs::File& file) {
            auto& self = Timer::from(file);
            {
                Control lock(self.control);
                self.disarm();
            }
            self.drop();
        },
    .ready = [](vfs::File& file) -> unsigned {
        return Timer::from(file).signaled() ? TU_POLLIN : 0;
    },
    .source = [](vfs::File& file) { return &Timer::from(file).changes; },
    .stat = Description::stat,
    .close_last = Description::close,
    .read_empty = true,
};
}

long timer_file(int clock, unsigned flags) {
    if ((flags & ~accepted_flags) || (clock != TU_CLOCK_MONOTONIC && clock != TU_CLOCK_REALTIME))
        return -TU_EINVAL;
    return publish<Timer>(timers, flags, clock == TU_CLOCK_REALTIME);
}

long get_timer(int fd, uintptr_t value) {
    Pin pin;
    if (auto error = pin.acquire(fd, timers))
        return error;
    auto& self = Timer::from(*pin.file);
    tunix_itimerspec result;
    {
        Control lock(self.control);
        result = self.snapshot();
    }
    return copy_to(*current_task()->process->space, value, &result, sizeof(result)) ? 0
                                                                                    : -TU_EFAULT;
}

long set_timer(int fd, unsigned flags, uintptr_t value, uintptr_t previous) {
    if (flags & ~(absolute | cancel_on_set))
        return -TU_EINVAL;
    auto& space = *current_task()->process->space;
    tunix_itimerspec spec;
    if (!copy_from(space, &spec, value, sizeof(spec)))
        return -TU_EFAULT;
    uint64_t period, initial;
    if (!wait_deadline(spec.it_interval, 0, true, period) ||
        !wait_deadline(spec.it_value, 0, true, initial))
        return -TU_EINVAL;
    Pin pin;
    if (auto error = pin.acquire(fd, timers))
        return error;
    auto& self = Timer::from(*pin.file);
    tunix_itimerspec prior{};
    {
        Control lock(self.control);
        uint64_t deadline = initial;
        if (!(flags & absolute) && !interval_timer::deadline(clock::now(), initial, deadline))
            return -TU_EINVAL;
        if (previous)
            prior = self.snapshot();
        self.disarm();
        self.period = period;
        self.deadline = deadline;
        self.wall = initial && self.realtime && (flags & absolute);
        self.cancel = self.wall && (flags & cancel_on_set);
        self.canceled = false;
        self.arm();
    }
    return !previous || copy_to(space, previous, &prior, sizeof(prior)) ? 0 : -TU_EFAULT;
}

void step_clock(uint64_t generation, uint64_t cutoff) {
    // Detach a finite cohort. Concurrent removal can unlink from either
    // list. A pin covers the gap between membership and control locks.
    Timer* remaining;
    {
        LockedIrq guard(wall_lock);
        remaining = wall_timers;
        wall_timers = nullptr;
        if (remaining)
            remaining->previous = &remaining;
    }
    for (;;) {
        Timer* item;
        {
            LockedIrq guard(wall_lock);
            item = remaining;
            if (!item)
                return;
            item->unlink();
            item->link();
            __atomic_add_fetch(&item->refs, 1u, __ATOMIC_RELAXED);
        }
        item->step(generation, cutoff);
        item->drop();
    }
}
}

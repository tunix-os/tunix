// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pager.hpp>
#include <kernel/compression.hpp>
#include <kernel/clock.hpp>
#include <kernel/heap.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/memory.hpp>
#include "user_internal.hpp"
#include "linux_signal.hpp"
#include <kernel/terminal.hpp>
#include <kernel/x86_io.hpp>
#include <stddef.h>
#include <tunix/jump.h>
#include <tunix/service.h>
#include <tunix/service_io.h>
#include <tunix/cpu_clock.h>
#include <new>

namespace kernel::user {
struct QueuedSignal {
    tunix_siginfo_v2 info;
    UserAccount* account;
    task_resource::Ticket charge;
    QueuedSignal* next = nullptr;
    RecycleSignal recycle = nullptr;
    void* context = nullptr;
    uint64_t callback_image = 0;
};

namespace {
// The only writer of a live task's backing ticket is the running task.
static bool ensure_shadow_push(Task& task, uintptr_t ssp) {
    if (!valid_shadow_stack(task.shadow_base, ssp) || ssp < task.shadow_base + 4096 + 8)
        return false;
    const auto old = task.shadow_charge.bytes();
    const auto low = task.shadow_base + 4096 + shadow_stack_bytes - old;
    if (ssp - 8 >= low)
        return true;
    if (ssp != low || !task.admission.resize_backing(task.shadow_charge, old + 4096))
        return false;
    if (populate_shadow_page(*task.process->space, task.shadow_base, low - 4096))
        return true;
    if (!task.admission.resize_backing(task.shadow_charge, old))
        debug::panic("cet", "shadow fault rollback");
    return false;
}

constexpr uint64_t bit(int signo) {
    return 1ull << (signo - 1);
}

constexpr uint64_t unmaskable = bit(TU_SIGKILL) | bit(TU_SIGSTOP);
constexpr uint64_t supported = UINT64_MAX;

struct SignalDeliveryFrame {
    tunix_signal_frame legacy;
    tunix_siginfo_v2 extended;
};

bool valid_signal(int signo) {
    return signo > 0 && signo <= TU_SIGRTMAX;
}

bool ignored_default(int signo) {
    return signo == TU_SIGCHLD || signo == TU_SIGURG || signo == TU_SIGWINCH || signo == TU_SIGCONT;
}

bool stop_default(int signo) {
    return signo == TU_SIGSTOP || signo == TU_SIGTSTP || signo == TU_SIGTTIN || signo == TU_SIGTTOU;
}

bool on_alternate_stack(const Task& task, uintptr_t sp) {
    return task.alternate_stack_size && sp >= task.alternate_stack &&
           sp - task.alternate_stack < task.alternate_stack_size;
}

SignalSave* allocate_signal_frame(Task& task) {
    if (auto* spare = task.signal_spare) {
        task.signal_spare = nullptr;
        spare->previous = nullptr;
        return spare;
    }
    task_resource::Ticket charge;
    const auto bytes = sizeof(SignalSave) + x86::xstate::bytes();
    if (!task.admission.resize_backing(charge, bytes, task_resource::Kind::metadata))
        return nullptr;
    auto* storage = memory::allocate(bytes, alignof(SignalSave));
    if (!storage) {
        task.admission.resize_backing(charge, 0);
        return nullptr;
    }
    auto* save = new (storage) SignalSave{};
    save->charge = static_cast<task_resource::Ticket&&>(charge);
    __builtin_memset(save->image(), 0, x86::xstate::bytes());
    return save;
}

void free_signal_frame(Task& task, SignalSave* save) {
    task_resource::Ticket charge(static_cast<task_resource::Ticket&&>(save->charge));
    save->~SignalSave();
    memory::deallocate(save);
    task.admission.resize_backing(charge, 0);
}

void pop_signal_frame(Task& task) {
    auto* save = task.signal_frame;
    task.signal_frame = save->previous;
    if (task.signal_spare)
        free_signal_frame(task, save);
    else
        task.signal_spare = save;
}

// Linux libc can unwind out of a handler entirely in userspace. On the
// same downward-growing shadow stack, passing a saved SSP abandons that
// handler. At equality preserve an interrupted restorer between RET and
// rt_sigreturn, identified by the stack slot it just consumed. Never import
// the skipped user frames or restore their xstate. Only the current task
// changes this list, at delivery and return, not on every system call.
void discard_unwound_linux_frames(Task& task, uintptr_t ssp, uintptr_t rsp) {
    while (const auto* save = task.signal_frame) {
        if (ssp < save->shadow_ssp || (ssp == save->shadow_ssp && rsp == save->address + 8))
            break;
        pop_signal_frame(task);
    }
}

// Called with tasks_lock held. The accepting task's wait predicate only
// examines this publication, so notifying cannot invert the task/queue locks.
void notify_acceptor(Task& task) {
    __atomic_store_n(&task.signal_wait_notified, true, __ATOMIC_RELEASE);
    task.interrupt_wait->wake_one();
}

// tasks_lock -> source -> queue. Poll callbacks only schedule a recheck,
// never query or take a pending signal under the source lock.
void notify_signal_source(Process& p) {
    if (p.signal_observed)
        p.signal_events.notify();
}

tunix_sigaction action(Process& p, int signo, bool delivery = false) {
    ActionGuard guard(p.actions->lock);
    const auto result = p.actions->entries[signo];
    if (delivery && result.handler > 1 && (result.flags & TU_SA_RESETHAND)) {
        LockedIrq publication(p.actions->publication);
        p.actions->entries[signo] = {};
    }
    return result;
}

bool valid_context(Process& p, const x86::InterruptFrame& frame) {
    return valid_range(frame.rsp, 1) && executable(*p.space, frame.rip);
}

void sanitize(x86::InterruptFrame& frame) {
    frame.cs = x86::user_code_selector;
    frame.ss = x86::user_data_selector;
    // Keep arithmetic flags, DF, TF, RF and AC; never import IOPL, NT or VM.
    frame.rflags = (frame.rflags & 0x00050dd5ull) | 0x202;
}

void stop(Process& p, int signo) {
    bool changed;
    {
        LockedIrq guard(p.tasks_lock);
        changed = !p.stopped;
        __atomic_store_n(&p.stopped, true, __ATOMIC_RELEASE);
        if (changed) {
            p.stop_reported = false;
            p.stop_event = false;
        }
        p.stop_signal = signo;
        p.continue_event = false;
        for (auto* t = p.tasks; t; t = t->next)
            __atomic_store_n(&t->thread->interrupt_requested, true, __ATOMIC_RELEASE);
    }
    wake_interruptible(p);
    publish_job_stop(p);
}
}

void publish_job_stop(Process& p) {
    bool notify = false;
    int signo = TU_SIGSTOP;
    {
        LockedIrq guard(p.tasks_lock);
        if (p.stopped && !p.dying && !p.stop_reported && p.live_tasks &&
            p.parked_tasks == p.live_tasks) {
            p.stop_reported = true;
            p.stop_event = true;
            ++p.job_event_epoch;
            signo = p.stop_signal;
            notify = true;
        }
    }
    if (notify)
        send_child_event(p, TU_CLD_STOPPED, signo);
}

void release_signal_frames(Task& task) {
    while (task.signal_frame)
        pop_signal_frame(task);
    if (auto* spare = task.signal_spare) {
        task.signal_spare = nullptr;
        free_signal_frame(task, spare);
    }
}

bool copy_signal_frames(Task& child, const Task& parent) {
    auto** next = &child.signal_frame;
    for (auto* saved = parent.signal_frame; saved; saved = saved->previous) {
        auto* copy = allocate_signal_frame(child);
        if (!copy)
            return false; // The unpublished task's destructor releases the prefix.
        copy->address = saved->address;
        copy->shadow_ssp = saved->shadow_ssp;
        copy->frame = saved->frame;
        copy->mask = saved->mask;
        x86::copy_ram(copy->image(), saved->image(), x86::xstate::bytes());
        *next = copy;
        next = &copy->previous;
    }
    return true;
}

InterruptWait::InterruptWait(thread::WaitQueue& queue) : task_(current_task()) {
    if (!task_)
        return;
    LockedIrq guard(task_->process->tasks_lock);
    if (task_->interrupt_wait)
        debug::panic("wait", "nested interruptible registration");
    task_->interrupt_wait = &queue;
}

InterruptWait::~InterruptWait() {
    if (!task_)
        return;
    LockedIrq guard(task_->process->tasks_lock);
    task_->interrupt_wait = nullptr;
}

void wake_interruptible(Process& p) {
    p.events.wake_all();
    {
        LockedIrq guard(p.tasks_lock);
        for (auto* t = p.tasks; t; t = t->next) {
            if (!__atomic_load_n(&t->thread->interrupt_requested, __ATOMIC_ACQUIRE))
                continue;
            if (t->interrupt_wait)
                t->interrupt_wait->wake_all();
            t->thread->sleep_queue.wake_all();
            thread::notify(*t->thread);
        }
    }
}

namespace {
void destroy_signal(QueuedSignal& entry) {
    if (entry.account)
        release_signal(entry.account);
    entry.~QueuedSignal();
    memory::deallocate(&entry);
}

void finish_signal(QueuedSignal* entry, tunix_siginfo_v2* delivered) {
    if (!entry)
        return;
    entry->next = nullptr;
    if (!entry->recycle || !entry->recycle(entry->context, entry, delivered))
        destroy_signal(*entry);
}

void release_signals(QueuedSignal* first) {
    while (first) {
        auto* next = first->next;
        finish_signal(first, nullptr);
        first = next;
    }
}

void withdraw(SignalQueue& queue, QueuedSignal*& retired) {
    if (queue.last) {
        queue.last->next = retired;
        retired = queue.first;
        queue = {};
    }
}

void append_signal(SignalQueue& queue, QueuedSignal* entry) {
    if (queue.last)
        queue.last->next = entry;
    else
        queue.first = entry;
    queue.last = entry;
}

QueuedSignal* pop_signal(SignalQueue& queue, tunix_siginfo_v2& info) {
    auto* entry = queue.first;
    if (!entry)
        return nullptr;
    info = entry->info;
    queue.first = entry->next;
    entry->next = nullptr;
    if (!queue.first)
        queue.last = nullptr;
    return entry;
}

/** Caller holds the receiving process's tasks lock. */
QueuedSignal* take_signal(Task& task, int signo, tunix_siginfo_v2& info) {
    if (signo < TU_SIGRTMIN) {
        info = task.info[signo];
        task.pending &= ~bit(signo);
        return nullptr;
    }
    auto& queue = task.realtime[signo - TU_SIGRTMIN];
    auto* entry = pop_signal(queue, info);
    if (!queue.first)
        task.pending &= ~bit(signo);
    return entry;
}

QueuedSignal* take_signal(Process& process, int signo, tunix_siginfo_v2& info) {
    auto& queue = process.queued[signo];
    auto* entry = pop_signal(queue, info);
    if (!entry) {
        info = process.info[signo];
        process.coalesced &= ~bit(signo);
    }
    if (!queue.first && !(process.coalesced & bit(signo)))
        process.pending &= ~bit(signo);
    return entry;
}

long publish_queued(Process& process, Task* target, QueuedSignal* entry) {
    const auto signo = entry->info.base.signo;
    long result = 0;
    bool wake = false;
    {
        LockedIrq publication(process.actions->publication);
        LockedIrq tasks(process.tasks_lock);
        if (process.dying || __atomic_load_n(&process.state, __ATOMIC_ACQUIRE) != State::live ||
            (target && (target->exiting || target->retiring))) {
            result = -TU_ESRCH;
        } else if (process.actions->entries[signo].handler != 1) {
            const auto index = signo - TU_SIGRTMIN;
            auto& queue = target ? target->realtime[index] : process.queued[signo];
            append_signal(queue, entry);
            (target ? target->pending : process.pending) |= bit(signo);
            notify_signal_source(process);
            entry = nullptr; // Queue owns the charge.
            for (auto* task = target ? target : process.tasks; task;
                 task = target ? nullptr : task->next) {
                if (task->exiting)
                    continue;
                if (task->signal_wait_set & bit(signo)) {
                    notify_acceptor(*task);
                    break;
                }
                if (task->mask & bit(signo))
                    continue;
                __atomic_store_n(&task->thread->interrupt_requested, true, __ATOMIC_RELEASE);
                if (task->interrupt_wait)
                    task->interrupt_wait->wake_all();
                task->thread->sleep_queue.wake_all();
                thread::notify(*task->thread);
                wake = true;
                break;
            }
        }
    }
    if (wake)
        process.events.wake_all();
    release_signals(entry);
    return result;
}

long queue_realtime(Process& process, Task* target, const tunix_siginfo_v2& info) {
    {
        LockedIrq publication(process.actions->publication);
        if (process.actions->entries[info.base.signo].handler == 1)
            return 0;
    }
    auto* entry = prepare_signal(process, info);
    return entry ? publish_queued(process, target, entry) : -TU_EAGAIN;
}
}

static QueuedSignal* prepare_record(const tunix_siginfo_v2& info, UserAccount* account) {
    task_resource::Ticket charge;
    void* storage = nullptr;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(QueuedSignal)) == task_resource::Error::none)
        storage = memory::allocate(sizeof(QueuedSignal), alignof(QueuedSignal));
    if (!storage) {
        if (account)
            release_signal(account);
        return nullptr;
    }
    charge.commit();
    return new (storage) QueuedSignal{info, account, static_cast<task_resource::Ticket&&>(charge)};
}

QueuedSignal* prepare_signal(Process& process, const tunix_siginfo_v2& info) {
    if (!valid_signal(info.base.signo))
        return nullptr;
    auto* account = admit_signal(process);
    return account ? prepare_record(info, account) : nullptr;
}

QueuedSignal* prepare_callback(Process& process, uint64_t token) {
    auto* entry = prepare_record({{0, 0, 0, 0, {token}}, 0, 0}, nullptr);
    if (entry)
        entry->callback_image = __atomic_load_n(&process.image_epoch, __ATOMIC_ACQUIRE);
    return entry;
}

bool try_publish_callback(Process& process, QueuedSignal* entry, bool deliver) {
    {
        LockedIrq guard(process.callback_lock);
        if (__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE) ||
            entry->callback_image != __atomic_load_n(&process.image_epoch, __ATOMIC_ACQUIRE))
            return false;
        if (!deliver)
            entry->info.base.address |= TU_CALLBACK_WITHDRAWN;
        append_signal(process.callbacks, entry);
    }
    process.callback_ready.wake_one();
    return true;
}

void publish_callback(Process& process, QueuedSignal* entry, bool deliver) {
    if (!try_publish_callback(process, entry, deliver))
        finish_signal(entry, nullptr);
}

long callback_event(uint64_t operation) {
    auto& process = *current_task()->process;
    if (operation == TU_CALLBACK_WAKE) {
        {
            LockedIrq guard(process.callback_lock);
            process.callback_wake = true;
        }
        process.callback_ready.wake_one();
        return 0;
    }
    if (operation != TU_CALLBACK_WAIT)
        return -TU_EINVAL;

    InterruptWait registration(process.callback_ready);
    const auto ready = [](void* context) {
        auto& owner = *static_cast<Process*>(context);
        LockedIrq guard(owner.callback_lock);
        return owner.callback_wake || owner.callbacks.first;
    };
    for (;;) {
        tunix_siginfo_v2 info{};
        QueuedSignal* entry;
        {
            LockedIrq guard(process.callback_lock);
            if (process.callback_wake) {
                process.callback_wake = false;
                return 0;
            }
            entry = pop_signal(process.callbacks, info);
        }
        if (entry) {
            finish_signal(entry, &info);
            return long(info.base.address);
        }
        if (process.callback_ready.wait(ready, &process, UINT64_MAX, true) !=
            thread::WaitResult::ready)
            return -TU_EINTR;
    }
}

void retire_callbacks(Process& process) {
    QueuedSignal* list = nullptr;
    {
        LockedIrq guard(process.callback_lock);
        withdraw(process.callbacks, list);
        process.callback_wake = false;
    }
    release_signals(list);
}

void drop_prepared_signal(QueuedSignal* entry) {
    if (entry)
        destroy_signal(*entry);
}

void set_signal_recycler(QueuedSignal& entry, RecycleSignal recycle, void* context) {
    entry.recycle = recycle;
    entry.context = context;
}

void retire_signal_queues(Task& task) {
    QueuedSignal* list = nullptr;
    for (auto& queue : task.realtime)
        withdraw(queue, list);
    release_signals(list);
}

void retire_signal_queues(Process& process) {
    QueuedSignal* list = nullptr;
    {
        LockedIrq guard(process.tasks_lock);
        for (auto& queue : process.queued)
            withdraw(queue, list);
    }
    release_signals(list);
}

// Timers run on the existing deferred consumer: never acquire ActionGuard,
// allocate, or wake unrelated processes. Publication exclusion serializes the
// SIG_IGN decision with disposition changes and pending-bit withdrawal.
void post_alarm(Process& p) {
    bool wake = false;
    {
        LockedIrq publication(p.actions->publication);
        LockedIrq tasks(p.tasks_lock);
        if (__atomic_load_n(&p.state, __ATOMIC_ACQUIRE) != State::live ||
            __atomic_load_n(&p.dying, __ATOMIC_ACQUIRE) ||
            p.actions->entries[TU_SIGALRM].handler == 1)
            return;
        if (!(p.coalesced & bit(TU_SIGALRM)))
            p.info[TU_SIGALRM] = {{TU_SIGALRM, 128, 0, 0, {0}}, 0, 0};
        p.coalesced |= bit(TU_SIGALRM);
        p.pending |= bit(TU_SIGALRM);
        notify_signal_source(p);
        for (auto* t = p.tasks; t; t = t->next) {
            if (t->signal_wait_set & bit(TU_SIGALRM)) {
                notify_acceptor(*t);
                break;
            }
            if (!(__atomic_load_n(&t->mask, __ATOMIC_ACQUIRE) & bit(TU_SIGALRM))) {
                __atomic_store_n(&t->thread->interrupt_requested, true, __ATOMIC_RELEASE);
                wake = true;
                break;
            }
        }
    }
    // Without an interested waiter, masked alarms stay pending. Unmasking
    // executes the normal return-to-userspace delivery gate.
    if (wake)
        wake_interruptible(p);
}

bool no_zombie(Process& p) {
    const auto a = action(p, TU_SIGCHLD);
    return a.handler == 1 || (a.flags & TU_SA_NOCLDWAIT);
}

// Pending ordinary signals coalesce. Dispositions are process resources;
// masks and synchronous/thread-directed pending signals belong to each task.
static void post_ordinary(Process& p, int signo, const tunix_siginfo_v2& info, Task* target) {
    if (!valid_signal(signo) || signo >= TU_SIGRTMIN ||
        __atomic_load_n(&p.state, __ATOMIC_ACQUIRE) != State::live)
        return;
    if (signo == TU_SIGKILL) {
        terminate(p, signo);
        return;
    }
    const auto a = action(p, signo);
    bool resumed = false;
    {
        LockedIrq guard(p.tasks_lock);
        if (signo == TU_SIGCONT) {
            resumed = p.stopped;
            __atomic_store_n(&p.stopped, false, __ATOMIC_RELEASE);
            p.pending &= ~(bit(TU_SIGSTOP) | bit(TU_SIGTSTP) | bit(TU_SIGTTIN) | bit(TU_SIGTTOU));
            p.coalesced &= ~(bit(TU_SIGSTOP) | bit(TU_SIGTSTP) | bit(TU_SIGTTIN) | bit(TU_SIGTTOU));
            for (auto* t = p.tasks; t; t = t->next)
                t->pending &=
                    ~(bit(TU_SIGSTOP) | bit(TU_SIGTSTP) | bit(TU_SIGTTIN) | bit(TU_SIGTTOU));
            if (resumed) {
                p.continue_event = true;
                p.stop_event = false;
                ++p.job_event_epoch;
            }
        } else if (stop_default(signo)) {
            p.pending &= ~bit(TU_SIGCONT);
            p.coalesced &= ~bit(TU_SIGCONT);
            for (auto* t = p.tasks; t; t = t->next)
                t->pending &= ~bit(TU_SIGCONT);
        }
        bool eligible = false;
        for (auto* t = p.tasks; t; t = t->next)
            if ((!target || target == t) &&
                !(__atomic_load_n(&t->mask, __ATOMIC_ACQUIRE) & bit(signo)))
                eligible = true;
        // Default-ignore signals remain pending while blocked; explicit
        // SIG_IGN always discards them, independently of thread masks.
        const bool ignored = a.handler == 1 || (!a.handler && ignored_default(signo) && eligible);
        if (!ignored) {
            if (target) {
                if (!(target->pending & bit(signo)))
                    target->info[signo] = info;
                target->pending |= bit(signo);
            } else {
                if (!(p.coalesced & bit(signo)))
                    p.info[signo] = info;
                p.coalesced |= bit(signo);
                p.pending |= bit(signo);
            }
            notify_signal_source(p);
            for (auto* t = p.tasks; t; t = t->next) {
                if (target && target != t)
                    continue;
                if (t->signal_wait_set & bit(signo)) {
                    notify_acceptor(*t);
                    break;
                }
                if (!(__atomic_load_n(&t->mask, __ATOMIC_ACQUIRE) & bit(signo))) {
                    __atomic_store_n(&t->thread->interrupt_requested, true, __ATOMIC_RELEASE);
                    break; // Exactly one eligible task handles a process signal.
                }
            }
        }
    }
    wake_interruptible(p);
    if (resumed)
        send_child_event(p, TU_CLD_CONTINUED, TU_SIGCONT);
}

void post_signal(Process& p, int signo, const tunix_siginfo& info, Task* target) {
    const tunix_siginfo_v2 extended{info, signo == TU_SIGCHLD ? uint32_t(info.uid) : 0, 0};
    if (signo >= TU_SIGRTMIN && signo <= TU_SIGRTMAX)
        (void)queue_realtime(p, target, extended);
    else
        post_ordinary(p, signo, extended, target);
}

void publish_signal(Process& process, QueuedSignal* entry) {
    if (!entry)
        return;
    const auto signo = entry->info.base.signo;
    if (signo == TU_SIGKILL || signo == TU_SIGCONT || stop_default(signo) ||
        ignored_default(signo)) {
        post_ordinary(process, signo, entry->info, nullptr);
        finish_signal(entry, nullptr);
    } else
        (void)publish_queued(process, nullptr, entry);
}

long signal_action(int signo, uintptr_t address, uintptr_t previous) {
    if (!valid_signal(signo) || signo == TU_SIGKILL || signo == TU_SIGSTOP)
        return -TU_EINVAL;
    auto& p = *current_task()->process;
    tunix_sigaction replacement{};
    const bool linux_worker = p.space->abi == ExecutionAbi::linux_x86_64;
    const uint64_t flags = TU_SA_NOCLDSTOP | TU_SA_NOCLDWAIT | TU_SA_SIGINFO | TU_SA_RESTART |
                           TU_SA_NODEFER | TU_SA_RESETHAND | TU_SA_ONSTACK |
                           (linux_worker ? linux_signal::restorer : TU_SA_INFO_V2);
    if (address) {
        if (!copy_from(*p.space, &replacement, address, sizeof(replacement)))
            return -TU_EFAULT;
        if ((replacement.flags & ~flags) || (replacement.mask & ~supported) ||
            (linux_worker && replacement.handler > 1 &&
             !(replacement.flags & linux_signal::restorer)) ||
            (replacement.handler > 1 && (!executable(*p.space, replacement.handler) ||
                                         !executable(*p.space, replacement.restorer))))
            return -TU_EINVAL;
        replacement.mask &= ~unmaskable;
    }
    QueuedSignal* retired = nullptr;
    {
        ActionGuard guard(p.actions->lock);
        const auto old = p.actions->entries[signo];
        if (previous && !copy_to(*p.space, previous, &old, sizeof(old)))
            return -TU_EFAULT;
        if (address) {
            LockedIrq publication(p.actions->publication);
            p.actions->entries[signo] = replacement;
            if (replacement.handler == 1 || (!replacement.handler && ignored_default(signo))) {
                LockedIrq guard(p.tasks_lock);
                p.pending &= ~bit(signo);
                p.coalesced &= ~bit(signo);
                withdraw(p.queued[signo], retired);
                for (auto* t = p.tasks; t; t = t->next) {
                    t->pending &= ~bit(signo);
                    if (signo >= TU_SIGRTMIN)
                        withdraw(t->realtime[signo - TU_SIGRTMIN], retired);
                }
            }
        }
    }
    release_signals(retired);
    if (address) {
        if (signo == TU_SIGCHLD && no_zombie(p))
            discard_child_statuses(p);
    }
    return 0;
}

long signal_mask(int how, uintptr_t address, uintptr_t previous) {
    auto& task = *current_task();
    auto& p = *task.process;
    uint64_t replacement = 0;
    if (address) {
        if (how < TU_SIG_BLOCK || how > TU_SIG_SETMASK)
            return -TU_EINVAL;
        if (!copy_from(*p.space, &replacement, address, 8))
            return -TU_EFAULT;
        if (replacement & ~supported)
            return -TU_EINVAL;
    }
    const auto old = __atomic_load_n(&task.mask, __ATOMIC_ACQUIRE);
    if (previous && !copy_to(*p.space, previous, &old, 8))
        return -TU_EFAULT;
    if (address) {
        LockedIrq guard(p.tasks_lock);
        auto mask = how == TU_SIG_SETMASK ? replacement
                    : how == TU_SIG_BLOCK ? old | replacement
                                          : old & ~replacement;
        __atomic_store_n(&task.mask, mask & ~unmaskable, __ATOMIC_RELEASE);
    }
    return 0;
}

long signal_pending(uintptr_t address) {
    auto& task = *current_task();
    auto& p = *task.process;
    uint64_t pending;
    {
        LockedIrq guard(p.tasks_lock);
        pending = (p.pending | task.pending) & __atomic_load_n(&task.mask, __ATOMIC_ACQUIRE);
    }
    return copy_to(*p.space, address, &pending, 8) ? 0 : -TU_EFAULT;
}

long signal_altstack(uintptr_t sp, uintptr_t input, uintptr_t output) {
    auto& task = *current_task();
    auto& vm = *task.process->space;
    const bool active = on_alternate_stack(task, sp);
    tunix_sigstack replacement{};
    if (input) {
        if (!copy_from(vm, &replacement, input, sizeof(replacement)))
            return -TU_EFAULT;
        if (active)
            return -TU_EPERM;
        if (replacement.flags && replacement.flags != TU_SS_DISABLE)
            return -TU_EINVAL;
        if (!replacement.flags) {
            if (replacement.size < TU_MINSIGSTKSZ)
                return -TU_ENOMEM;
            if (!valid_range(replacement.base, replacement.size))
                return -TU_EINVAL;
        }
    }
    if (output) {
        const tunix_sigstack previous{task.alternate_stack,
                                      !task.alternate_stack_size ? TU_SS_DISABLE
                                      : active                   ? TU_SS_ONSTACK
                                                                 : 0,
                                      0, task.alternate_stack_size};
        if (!copy_to(vm, output, &previous, sizeof(previous)))
            return -TU_EFAULT;
    }
    if (input) {
        task.alternate_stack = replacement.flags ? 0 : replacement.base;
        task.alternate_stack_size = replacement.flags ? 0 : replacement.size;
    }
    return 0;
}

bool take_pending_signal(uint64_t mask, tunix_siginfo_v2& info) {
    auto& task = *current_task();
    auto& process = *task.process;
    QueuedSignal* retired;
    {
        LockedIrq guard(process.tasks_lock);
        const auto local = task.pending & mask & ~unmaskable;
        const auto ready = local ? local : process.pending & mask & ~unmaskable;
        if (!ready)
            return false;
        const int signo = __builtin_ctzll(ready) + 1;
        retired = local ? take_signal(task, signo, info) : take_signal(process, signo, info);
    }
    finish_signal(retired, &info);
    return true;
}

long signal_accept(uintptr_t mask, uintptr_t output, uintptr_t timeout, size_t info_bytes) {
    if (info_bytes && info_bytes != sizeof(tunix_siginfo_v2))
        return -TU_EINVAL;
    auto& task = *current_task();
    auto& process = *task.process;
    uint64_t selected;
    if (!copy_from(*process.space, &selected, mask, sizeof(selected)))
        return -TU_EFAULT;
    selected &= ~unmaskable;
    if (!selected || (selected & ~(supported & task.mask)))
        return -TU_EINVAL;

    uint64_t deadline = UINT64_MAX;
    if (timeout) {
        tunix_timespec time;
        if (!copy_from(*process.space, &time, timeout, sizeof(time)))
            return -TU_EFAULT;
        if (time.tv_sec < 0 || time.tv_nsec < 0 || time.tv_nsec >= 1000000000)
            return -TU_EINVAL;
        const auto available = UINT64_MAX - 1 - clock::now();
        const auto seconds = uint64_t(time.tv_sec), ns = uint64_t(time.tv_nsec);
        deadline = seconds > available / 1000000000 || ns > available - seconds * 1000000000
                       ? UINT64_MAX - 1
                       : UINT64_MAX - 1 - available + seconds * 1000000000 + ns;
    }

    thread::WaitQueue queue;
    InterruptWait registration(queue);
    tunix_siginfo_v2 info{};
    QueuedSignal* retired = nullptr;
    auto waited = thread::WaitResult::ready;
    for (;;) {
        {
            LockedIrq guard(process.tasks_lock);
            if (const auto ready = (task.pending | process.pending) & selected) {
                const int signo = __builtin_ctzll(ready) + 1;
                retired = task.pending & bit(signo) ? take_signal(task, signo, info)
                                                    : take_signal(process, signo, info);
                task.signal_wait_set = 0;
                if (process.pending & selected)
                    for (auto* peer = process.tasks; peer; peer = peer->next) {
                        if (peer->signal_wait_set & process.pending) {
                            notify_acceptor(*peer);
                            break;
                        }
                    }
                waited = thread::WaitResult::ready;
                break;
            }
            if (waited != thread::WaitResult::ready) {
                task.signal_wait_set = 0;
                break;
            }
            task.signal_wait_set = selected;
            __atomic_store_n(&task.signal_wait_notified, false, __ATOMIC_RELEASE);
        }
        waited = queue.wait(
            [](void* raw) {
                const auto& task = *static_cast<Task*>(raw);
                return __atomic_load_n(&task.signal_wait_notified, __ATOMIC_ACQUIRE);
            },
            &task, deadline, true);
    }
    finish_signal(retired, &info);
    if (waited != thread::WaitResult::ready)
        return waited == thread::WaitResult::timed_out     ? -TU_EAGAIN
               : waited == thread::WaitResult::interrupted ? -TU_EINTR
                                                           : -TU_EINVAL;
    const auto bytes = info_bytes ? sizeof(info) : sizeof(info.base);
    if (output) {
        const bool copied = process.space->abi == ExecutionAbi::linux_x86_64
                                ? linux_signal::copy_info(*process.space, output, info)
                                : copy_to(*process.space, output, &info, bytes);
        if (!copied)
            return -TU_EFAULT;
    }
    return info.base.signo;
}

long signal_wait_mask(uintptr_t address) {
    if (!address)
        return 0;
    auto& task = *current_task();
    auto& process = *task.process;
    uint64_t mask;
    if (!copy_from(*process.space, &mask, address, sizeof(mask)))
        return -TU_EFAULT;
    if (mask & ~supported)
        return -TU_EINVAL;
    LockedIrq guard(process.tasks_lock);
    if (task.wait_mask || task.suspended_mask)
        return -TU_EINVAL;
    task.previous_mask = task.mask;
    task.wait_mask = true;
    __atomic_store_n(&task.mask, mask & ~unmaskable, __ATOMIC_RELEASE);
    if ((task.pending | process.pending) & ~task.mask)
        __atomic_store_n(&task.thread->interrupt_requested, true, __ATOMIC_RELEASE);
    return 0;
}

void signal_wait_restore(bool interrupted) {
    auto& task = *current_task();
    // EINTR keeps the temporary mask until return-to-user selects a handler.
    // Its saved context restores the original mask, just as for sigsuspend.
    if (!task.wait_mask || interrupted)
        return;
    LockedIrq guard(task.process->tasks_lock);
    __atomic_store_n(&task.mask, task.previous_mask, __ATOMIC_RELEASE);
    task.wait_mask = false;
    if ((task.pending | task.process->pending) & ~task.mask)
        __atomic_store_n(&task.thread->interrupt_requested, true, __ATOMIC_RELEASE);
}

long signal_suspend(uintptr_t address, bool pause) {
    auto& task = *current_task();
    auto& p = *task.process;
    uint64_t temporary = __atomic_load_n(&task.mask, __ATOMIC_ACQUIRE);
    if (!pause && !copy_from(*p.space, &temporary, address, 8))
        return -TU_EFAULT;
    if (temporary & ~supported)
        return -TU_EINVAL;
    {
        LockedIrq guard(p.tasks_lock);
        task.previous_mask = task.mask;
        task.suspended_mask = true;
        __atomic_store_n(&task.mask, temporary & ~unmaskable, __ATOMIC_RELEASE);
        if ((task.pending | p.pending) & ~task.mask)
            __atomic_store_n(&task.thread->interrupt_requested, true, __ATOMIC_RELEASE);
    }
    p.events.wait([](void*) { return false; }, nullptr, UINT64_MAX, true);
    return -TU_EINTR; // Signal delivery restores the old mask after its handler.
}

long drain_for_shutdown(bool include_services, int signal) {
    long remaining = 0;
    ProcessCursor cursor(0, nullptr, true);
    while (auto* target = cursor.next()) {
        const auto state = __atomic_load_n(&target->state, __ATOMIC_ACQUIRE);
        if (target->pid != 1 && state != State::zombie &&
            (include_services || active_service_role(*target) == service_image::Role::none)) {
            ++remaining;
            // A pre-fence fork may still be assembling. Count it until it
            // finishes and catch it on the next sweep, without signaling an
            // unpublished task. Zombie publication follows resource teardown.
            if (signal && state == State::live &&
                !__atomic_load_n(&target->dying, __ATOMIC_ACQUIRE) &&
                (signal != TU_SIGTERM || !target->shutdown_terminated)) {
                target->shutdown_terminated = true;
                post_signal(*target, signal, {signal, 0, 1, 0, 0});
            }
        }
        put(*target);
    }
    return remaining;
}

// Resolve once, then use that reference for the credential check and send.
// A confined caller learns nothing about PIDs outside its child table.
static long signal_recipient(Process& caller, int32_t pid, Process*& result) {
    if (pid != caller.pid && confinement::active(caller)) {
        result = lookup_signal_child(caller, pid);
        return result ? 0 : -TU_EPERM;
    }
    result = lookup(pid);
    return result ? 0 : -TU_ESRCH;
}

// Match the parent PID visible through getppid in a private process view.
static int32_t signal_sender(const Process& caller, const Process& recipient) {
    return recipient.domain && recipient.domain != caller.domain ? 0 : caller.pid;
}

long signal_send(int32_t pid, int signo, int32_t tid, uint64_t incarnation) {
    if (signo < 0 || signo > TU_SIGRTMAX)
        return -TU_EINVAL;
    auto& caller = *current_task();
    if (capability_mode(*caller.process) && pid != caller.process->pid)
        return -TU_EPERM;
    const auto authority = credentials(*caller.process);
    tunix_siginfo_v2 info{
        {signo, tid ? -6 : 0, caller.process->pid, 0, {0}}, authority.user.real, 0};
    const auto send = [&](Process& target) -> long {
        info.base.pid = signal_sender(*caller.process, target);
        if (signo >= TU_SIGRTMIN)
            return queue_realtime(target, nullptr, info);
        if (signo)
            post_ordinary(target, signo, info, nullptr);
        return 0;
    };
    if (tid) {
        auto* target = lookup_task(pid, tid, incarnation);
        if (!target)
            return -TU_ESRCH;
        auto* p = target->process;
        info.base.pid = signal_sender(*caller.process, *p);
        if (p != caller.process && !authority.may_signal(credentials(*p)) &&
            !(signo == TU_SIGCONT && same_session(*caller.process, *p))) {
            put_task(*target);
            return -TU_EPERM;
        }
        if (signo >= TU_SIGRTMIN) {
            const auto result = queue_realtime(*p, target, info);
            put_task(*target);
            return result;
        }
        // Pin the target membership while choosing the thread. Posting normally
        // takes tasks_lock itself, so place thread-directed pending state here.
        bool found = false;
        const auto a = signo ? action(*p, signo) : tunix_sigaction{};
        {
            LockedIrq guard(p->tasks_lock);
            auto* t = target;
            if (t->tid == tid && !t->exiting && __atomic_load_n(&t->visible, __ATOMIC_ACQUIRE)) {
                found = true;
                if (signo && signo != TU_SIGKILL && signo != TU_SIGSTOP && signo != TU_SIGCONT &&
                    a.handler != 1 &&
                    (a.handler || !ignored_default(signo) ||
                     (__atomic_load_n(&t->mask, __ATOMIC_ACQUIRE) & bit(signo)))) {
                    if (!(t->pending & bit(signo)))
                        t->info[signo] = info;
                    t->pending |= bit(signo);
                    notify_signal_source(*p);
                    if (t->signal_wait_set & bit(signo))
                        notify_acceptor(*t);
                    else if (!(__atomic_load_n(&t->mask, __ATOMIC_ACQUIRE) & bit(signo)))
                        __atomic_store_n(&t->thread->interrupt_requested, true, __ATOMIC_RELEASE);
                }
            }
        }
        if (found && signo) {
            if (signo == TU_SIGKILL || signo == TU_SIGSTOP || signo == TU_SIGCONT)
                post_signal(*p, signo, info.base);
            else
                wake_interruptible(*p);
        }
        put_task(*target);
        return found ? 0 : -TU_ESRCH;
    }
    if (pid > 0) {
        Process* p;
        if (auto error = signal_recipient(*caller.process, pid, p))
            return error;
        if (p != caller.process && !authority.may_signal(credentials(*p)) &&
            !(signo == TU_SIGCONT && same_session(*caller.process, *p))) {
            put(*p);
            return -TU_EPERM;
        }
        const auto result = send(*p);
        put(*p);
        return result;
    }
    // Group delivery succeeds when at least one selected target is permitted.
    bool found = false, allowed = false;
    long failed = 0;
    if (pid == INT32_MIN)
        return -TU_ESRCH;
    ProcessCursor cursor(pid == 0    ? __atomic_load_n(&caller.process->group, __ATOMIC_ACQUIRE)
                         : pid == -1 ? 0
                                     : -pid);
    while (auto* p = cursor.next()) {
        if (!p)
            continue;
        const bool selected =
            pid == 0 ? __atomic_load_n(&p->group, __ATOMIC_ACQUIRE) ==
                           __atomic_load_n(&caller.process->group, __ATOMIC_ACQUIRE)
            : pid == -1 ? p->pid != 1
                        : int64_t(__atomic_load_n(&p->group, __ATOMIC_ACQUIRE)) == -int64_t(pid);
        if (selected) {
            found = true;
            if (p == caller.process || authority.may_signal(credentials(*p)) ||
                (signo == TU_SIGCONT && same_session(*caller.process, *p))) {
                if (auto result = send(*p))
                    failed = result;
                else
                    allowed = true;
            }
        }
        put(*p);
    }
    return allowed ? 0 : failed ? failed : found ? -TU_EPERM : -TU_ESRCH;
}

long signal_queue(int32_t pid, int signo, uint64_t payload) {
    if (pid <= 0 || signo < 0 || signo > TU_SIGRTMAX)
        return -TU_EINVAL;
    if (!signo)
        return signal_send(pid, 0);
    auto& caller = *current_task()->process;
    if (capability_mode(caller) && pid != caller.pid)
        return -TU_EPERM;
    Process* target;
    if (auto error = signal_recipient(caller, pid, target))
        return error;
    const auto authority = credentials(caller);
    if (target != &caller && !authority.may_signal(credentials(*target))) {
        put(*target);
        return -TU_EPERM;
    }
    const tunix_siginfo_v2 info{
        {signo, -1, signal_sender(caller, *target), 0, {payload}}, authority.user.real, 0};
    long result = 0;
    if (signo >= TU_SIGRTMIN)
        result = queue_realtime(*target, nullptr, info);
    else
        post_ordinary(*target, signo, info, nullptr);
    put(*target);
    return result;
}

long thread_signal(uintptr_t address, int signo) {
    auto& process = *current_task()->process;
    tunix_clock_target target;
    if (!copy_from(*process.space, &target, address, sizeof(target)))
        return -TU_EFAULT;
    if (target.pid <= 0 || target.tid <= 0 || !target.process_generation ||
        !target.thread_incarnation)
        return -TU_EINVAL;
    if (target.pid != process.pid)
        return -TU_EPERM;
    if (target.process_generation != process.identity.generation)
        return -TU_ESRCH;
    return signal_send(target.pid, signo, target.tid, target.thread_incarnation);
}

long thread_cancel(uintptr_t address) {
    auto& process = *current_task()->process;
    tunix_clock_target identity;
    if (!copy_from(*process.space, &identity, address, sizeof(identity)))
        return -TU_EFAULT;
    if (identity.pid != process.pid)
        return -TU_EPERM;
    if (identity.process_generation != process.identity.generation || identity.tid <= 0 ||
        !identity.thread_incarnation)
        return -TU_ESRCH;
    auto* task = lookup_task(identity.pid, identity.tid, identity.thread_incarnation);
    if (!task)
        return -TU_ESRCH;
    bool live, interrupted = false;
    {
        LockedIrq guard(process.tasks_lock);
        live = !task->exiting && !task->retiring;
        constexpr auto interruptible = Task::cancel_active | Task::cancel_async;
        if (live &&
            (__atomic_fetch_or(&task->cancellation, Task::cancel_pending, __ATOMIC_ACQ_REL) &
             interruptible)) {
            interrupted = true;
            __atomic_store_n(&task->thread->interrupt_requested, true, __ATOMIC_RELEASE);
            if (task->interrupt_wait)
                task->interrupt_wait->wake_all();
            task->thread->sleep_queue.wake_all();
            thread::notify(*task->thread);
        }
    }
    if (interrupted)
        process.events.wake_all();
    put_task(*task);
    return live ? 0 : -TU_ESRCH;
}

long cancel_mode(uintptr_t entry) {
    auto& task = *current_task();
    if (entry && !executable(*task.process->space, entry))
        return -TU_EINVAL;
    task.cancel_entry = entry;
    if (entry)
        __atomic_fetch_or(&task.cancellation, Task::cancel_async, __ATOMIC_RELEASE);
    else
        __atomic_fetch_and(&task.cancellation, ~Task::cancel_async, __ATOMIC_RELEASE);
    return 0;
}

void signal_cancel_wait(Task& task) {
    LockedIrq guard(task.process->tasks_lock);
    if (!task.suspended_mask && !task.wait_mask)
        return;
    __atomic_store_n(&task.mask, task.previous_mask, __ATOMIC_RELEASE);
    task.suspended_mask = task.wait_mask = false;
}

// The current task exclusively owns its signal frames and shadow reservation.
// Validate everything before changing either: a rejected request is retryable.
long jump_restore(x86::InterruptFrame& frame, uintptr_t address, int value) {
    static_assert(sizeof(tunix_jump) == 88 && offsetof(tunix_jump, ssp) == 64 &&
                  offsetof(tunix_jump, flags) == 80);
    auto& task = *current_task();
    auto& p = *task.process;
    tunix_jump target;
    if (!copy_from(*p.space, &target, address, sizeof(target))) {
        return -TU_EFAULT;
    }
    const auto current_ssp = x86::rdmsr(0x6a7);
    if ((target.flags & ~uint64_t(TU_JUMP_MASK)) ||
        ((target.flags & TU_JUMP_MASK) && (target.mask & ~supported)) ||
        !valid_shadow_stack(task.shadow_base, current_ssp) ||
        !valid_shadow_stack(task.shadow_base, target.ssp) || target.ssp < current_ssp ||
        !valid_range(target.rsp, 1) || !executable(*p.space, target.rip)) {
        return -TU_EINVAL;
    }
    uintptr_t stack_floor = frame.rsp;
    auto* retained = task.signal_frame;
    while (retained && target.ssp >= retained->shadow_ssp) {
        const auto interrupted_sp = retained->frame.rsp;
        if (on_alternate_stack(task, stack_floor) && !on_alternate_stack(task, interrupted_sp))
            stack_floor = interrupted_sp;
        retained = retained->previous;
    }
    if (target.rsp < stack_floor)
        return -TU_EINVAL;
    // Unlike sigreturn, longjmp preserves the floating environment and PKRU at
    // invocation. Abandoned trusted xstate images are never imported from user
    // memory or restored.
    while (task.signal_frame != retained)
        pop_signal_frame(task);
    if (target.flags & TU_JUMP_MASK) {
        __atomic_store_n(&task.mask, target.mask & ~unmaskable, __ATOMIC_RELEASE);
    }
    frame.rbx = target.rbx;
    frame.rbp = target.rbp;
    frame.r12 = target.r12;
    frame.r13 = target.r13;
    frame.r14 = target.r14;
    frame.r15 = target.r15;
    frame.rsp = target.rsp;
    frame.rip = target.rip;
    x86::wrmsr(0x6a7, target.ssp);
    return value ? value : 1;
}

long signal_return(x86::InterruptFrame& frame) {
    auto& task = *current_task();
    auto& p = *task.process;
    if (!task.signal_frame)
        return -TU_EINVAL;
    const auto ssp = x86::rdmsr(0x6a7);
    if (p.space->abi == ExecutionAbi::linux_x86_64)
        discard_unwound_linux_frames(task, ssp, frame.rsp);
    if (!task.signal_frame || ssp != task.signal_frame->shadow_ssp ||
        !valid_shadow_stack(task.shadow_base, ssp)) {
        terminate(p, TU_SIGSEGV);
        return -TU_EFAULT;
    }
    auto& save = *task.signal_frame;
    auto replacement = save.frame;
    uint64_t mask = 0;
    const auto import = [&] {
        if (p.space->abi == ExecutionAbi::linux_x86_64)
            return linux_signal::restore(task, replacement, mask);
        tunix_signal_frame user_frame;
        if (!copy_from(*p.space, &user_frame, save.address, sizeof(user_frame)))
            return false;
        auto* destination = reinterpret_cast<uint8_t*>(&replacement);
        const auto* source = reinterpret_cast<const uint8_t*>(&user_frame.context);
        for (size_t i = 0; i < offsetof(tunix_context, signal_mask); ++i)
            destination[offsetof(x86::InterruptFrame, r15) + i] = source[i];
        mask = user_frame.context.signal_mask;
        return true;
    };
    if (frame.rsp != save.address + 8 || !import()) {
        terminate(p, TU_SIGSEGV);
        return -TU_EFAULT;
    }
    if (!valid_context(p, replacement)) {
        terminate(p, TU_SIGSEGV);
        return -TU_EFAULT;
    }
    sanitize(replacement);
    __atomic_store_n(&task.mask, mask & supported & ~unmaskable, __ATOMIC_RELEASE);
    // User-supplied XRSTOR headers/MXCSR could fault in ring 0. The protected
    // image restores the interrupted state without trusting those encodings.
    x86_xstate_restore(save.image());
    pop_signal_frame(task);
    frame = replacement;
    return long(frame.rax);
}

void deliver_signals(x86::InterruptFrame& frame) {
    auto& task = *current_task();
    auto& p = *task.process;
    if (task.robust_head)
        robust_return(task, frame);
    for (;;) {
        if (__atomic_load_n(&p.dying, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&task.terminate, __ATOMIC_ACQUIRE))
            exit_task(p.status, false);
        if (__atomic_load_n(&p.stopped, __ATOMIC_ACQUIRE)) {
            {
                LockedIrq guard(p.tasks_lock);
                if (!task.job_parked) {
                    task.job_parked = true;
                    ++p.parked_tasks;
                }
            }
            publish_job_stop(p);
            p.events.wait(
                [](void* pointer) {
                    auto& task = *static_cast<Task*>(pointer);
                    auto& p = *task.process;
                    return !__atomic_load_n(&p.stopped, __ATOMIC_ACQUIRE) ||
                           __atomic_load_n(&p.dying, __ATOMIC_ACQUIRE) ||
                           __atomic_load_n(&task.terminate, __ATOMIC_ACQUIRE);
                },
                &task);
            {
                LockedIrq guard(p.tasks_lock);
                task.job_parked = false;
                --p.parked_tasks;
            }
            continue;
        }
        int signo = 0;
        tunix_siginfo_v2 info{};
        QueuedSignal* retired = nullptr;
        {
            LockedIrq guard(p.tasks_lock);
            // A sibling may have initiated a process stop/exit after our outer
            // check. Those transitions publish interrupt_requested under this
            // same lock. Never erase their wake: we could otherwise enter an
            // indefinite syscall wait and prevent whole-process quiescence.
            if (p.stopped || p.dying || task.terminate)
                continue;
            __atomic_store_n(&task.thread->interrupt_requested, false, __ATOMIC_RELEASE);
            constexpr auto async_request = Task::cancel_pending | Task::cancel_async;
            if ((__atomic_load_n(&task.cancellation, __ATOMIC_ACQUIRE) & async_request) ==
                async_request) {
                // The entry never returns to the interrupted frame. Preserve
                // its ordinary stack and SSP for the libc cleanup chain.
                frame.rip = task.cancel_entry;
                task.cancel_entry = 0;
                __atomic_fetch_and(&task.cancellation, ~Task::cancel_async, __ATOMIC_RELEASE);
                return;
            }
            const auto pending = (task.pending | p.pending) & ~task.mask;
            if (pending) {
                signo = __builtin_ctzll(pending) + 1;
                retired = task.pending & bit(signo) ? take_signal(task, signo, info)
                                                    : take_signal(p, signo, info);
            }
        }
        finish_signal(retired, &info);
        if (!signo) {
            // Another eligible thread may have consumed a process-directed
            // signal. Sigsuspend still waits until this task catches a signal.
            if (task.suspended_mask) {
                p.events.wait([](void*) { return false; }, nullptr, UINT64_MAX, true);
                continue;
            }
            // Unlike sigsuspend, a completed poll must not wait indefinitely
            // if another task consumed the process-directed wakeup signal.
            if (task.wait_mask) {
                signal_wait_restore(false);
                continue; // Reconsider signals made eligible by the original mask.
            }
            if (task.terminal_retry) {
                task.terminal_retry = false;
                if (frame.vector == 256 && int64_t(frame.rax) == -TU_EINTR) {
                    frame.rax = task.syscall_number;
                    frame.rip -= 2;
                }
            }
            return;
        }
        auto a = action(p, signo, true);
        if (a.handler == 1 || (!a.handler && ignored_default(signo)))
            continue;
        if (!a.handler) {
            if (stop_default(signo)) {
                if (signo != TU_SIGSTOP && job_orphaned(p))
                    continue;
                stop(p, signo);
                continue;
            }
            terminate(p, signo);
            continue;
        }
        if (!valid_context(p, frame)) {
            terminate(p, TU_SIGSEGV);
            continue;
        }
        const bool terminal_retry = task.terminal_retry;
        task.terminal_retry = false;
        if (frame.vector == 256 && int64_t(frame.rax) == -TU_EINTR && (a.flags & TU_SA_RESTART) &&
            (terminal_retry || task.syscall_number == TU_WAITPID ||
             task.syscall_number == TU_WAITID || task.syscall_number == TU_FUTEX ||
             task.syscall_number == TU_IRQ_WAIT || task.syscall_number == TU_READ ||
             task.syscall_number == TU_WRITE || task.syscall_number == TU_READV ||
             task.syscall_number == TU_WRITEV || task.syscall_number == TU_PREADV ||
             task.syscall_number == TU_PWRITEV || task.syscall_number == TU_SENDTO ||
             task.syscall_number == TU_RECVFROM || task.syscall_number == TU_SENDMSG ||
             task.syscall_number == TU_RECVMSG ||
             // An interrupted binding wait has published no stream bytes.
             (task.syscall_number == TU_SERVICE_CONTROL && frame.rdi == TU_SERVICE_BINDING &&
              frame.rsi == TU_BINDING_WAIT) ||
             task.syscall_number == TU_SERVICE_ACCEPT ||
             task.syscall_number == TU_SERVICE_CONNECT)) {
            frame.rax =
                task.syscall_number | (task.syscall_cancel_point ? TU_SYSCALL_CANCEL_POINT : 0);
            frame.rip -= 2; // Retry the two-byte SYSCALL after sigreturn.
        }
        const bool linux_worker = p.space->abi == ExecutionAbi::linux_x86_64;
        const auto ssp = x86::rdmsr(0x6a7);
        if (linux_worker)
            discard_unwound_linux_frames(task, ssp, frame.rsp);
        auto* allocated = allocate_signal_frame(task);
        if (!allocated) {
            terminate(p, TU_SIGSEGV);
            continue;
        }
        allocated->previous = task.signal_frame;
        task.signal_frame = allocated;
        auto& save = *allocated;
        save.frame = frame;
        save.mask = (task.suspended_mask || task.wait_mask) ? task.previous_mask : task.mask;
        save.shadow_ssp = ssp;
        if (!valid_shadow_stack(task.shadow_base, save.shadow_ssp) ||
            !ensure_shadow_push(task, save.shadow_ssp) ||
            !write_shadow_stack(*p.space, save.shadow_ssp - 8, a.restorer)) {
            terminate(p, TU_SIGSEGV);
            continue;
        }
        x86_xstate_save_full(save.image());
        // Preserve the red zone even when nesting, and make handler RSP % 16 == 8.
        const bool on_alternate = on_alternate_stack(task, frame.rsp);
        const bool start_alternate =
            !on_alternate && task.alternate_stack_size && (a.flags & TU_SA_ONSTACK);
        const auto top =
            start_alternate ? task.alternate_stack + task.alternate_stack_size : frame.rsp;
        const auto base = on_alternate || start_alternate ? task.alternate_stack : bottom;
        const bool extended = a.flags & TU_SA_INFO_V2;
        const auto bytes = linux_worker ? sizeof(linux_signal::Frame)
                           : extended   ? sizeof(SignalDeliveryFrame)
                                        : sizeof(tunix_signal_frame);
        if (top - base < 128 + bytes + 15 + 8) {
            terminate(p, TU_SIGSEGV);
            continue;
        }
        save.address = ((top - 128 - bytes) & ~uintptr_t(15)) - 8;
        const auto publish = [&] {
            if (linux_worker)
                return linux_signal::publish(task, info, a.restorer, on_alternate);
            SignalDeliveryFrame user_frame{};
            auto& signal_frame = user_frame.legacy;
            signal_frame.return_address = a.restorer;
            signal_frame.info = info.base;
            if (extended)
                user_frame.extended = info;
            auto* destination = reinterpret_cast<uint8_t*>(&signal_frame.context);
            const auto* source = reinterpret_cast<const uint8_t*>(&frame);
            for (size_t i = 0; i < offsetof(tunix_context, signal_mask); ++i)
                destination[i] = source[offsetof(x86::InterruptFrame, r15) + i];
            signal_frame.context.signal_mask = save.mask;
            return copy_to(*p.space, save.address, &user_frame, bytes);
        };
        if (!publish()) {
            terminate(p, TU_SIGSEGV);
            continue;
        }
        task.suspended_mask = false;
        task.wait_mask = false;
        __atomic_store_n(&task.mask,
                         (task.mask | a.mask | ((a.flags & TU_SA_NODEFER) ? 0 : bit(signo))) &
                             ~unmaskable,
                         __ATOMIC_RELEASE);
        // Signals start with access to key 0, including their ordinary stack.
        // sigreturn restores the interrupted PKRU from the kernel-held image.
        x86::xstate::write_pkru(0);
        x86::wrmsr(0x6a7, save.shadow_ssp - 8);
        frame.rsp = save.address;
        frame.rip = a.handler;
        frame.rdi = signo;
        frame.rsi = save.address + (linux_worker ? offsetof(linux_signal::Frame, info)
                                    : extended   ? offsetof(SignalDeliveryFrame, extended)
                                                 : offsetof(tunix_signal_frame, info));
        frame.rdx = save.address + (linux_worker ? offsetof(linux_signal::Frame, context)
                                                 : offsetof(tunix_signal_frame, context));
        frame.rflags &= ~((1ull << 8) | (1ull << 10)); // TF/DF are restored by sigreturn.
        return;
    }
}

bool fault(x86::InterruptFrame& frame) {
    auto* task = current_task();
    if (!task)
        return false;
    x86::enable_interrupts();
    if (frame.vector == 14 && frame.error == 0x46) {
        // An implicit user CALL writes precisely one return address below SSP.
        const auto ssp = x86::rdmsr(0x6a7);
        if (ssp == task->shadow_base + 4096 + shadow_stack_bytes - task->shadow_charge.bytes() &&
            ssp == frame.cr2 + 8 && ensure_shadow_push(*task, ssp)) {
            x86::disable_interrupts();
            return true;
        }
    }
    const auto memory_fault =
        frame.vector == 14 ? resolve_fault_result(*task->process->space, frame.cr2, frame.error)
                           : FaultResult::protection;
    if (memory_fault == FaultResult::resolved) {
        x86::disable_interrupts();
        return true;
    }
    if (frame.vector == 14 && recover_copy_fault(*task->process->space, frame.rip, frame.error)) {
        x86::disable_interrupts();
        return true;
    }
    if (memory_fault == FaultResult::allocation) {
        // Bounded reclaim has failed. Terminate the faulting process rather than
        // inventing an address-protection error or selecting an unrelated victim.
        KLOG(error, "vm",
             "out of memory pid=%u address=%x free-pages=%u; terminating faulting process",
             uint64_t(task->process->pid), frame.cr2, uint64_t(memory::pages.free_pages()));
        const auto pool = vm::compressed::stats();
        const auto pager = vm::pager::stats();
        KLOG(
            error, "pager",
            "pool=%u cap=%u entries=%u savings-reject=%u cap-reject=%u alloc-fail=%u scans=%u direct=%u progress=%u",
            pool.charged_bytes, vm::compressed::limit(), pool.entries, pool.rejected_savings,
            pool.rejected_capacity, pool.allocation_failures, pager.scans, pager.direct_attempts,
            pager.direct_progress);
        terminate(*task->process, TU_SIGKILL);
        x86::disable_interrupts();
        return true;
    }
    const int signo = frame.vector == 0 || frame.vector == 16 || frame.vector == 19 ? TU_SIGFPE
                      : frame.vector == 6                                           ? TU_SIGILL
                      : frame.vector == 3 || frame.vector == 1                      ? TU_SIGTRAP
                      : frame.vector == 17 || memory_fault == FaultResult::backing_eof ||
                              memory_fault == FaultResult::backing_allocation
                          ? TU_SIGBUS
                          : TU_SIGSEGV;
    if (signo == TU_SIGBUS)
        KLOG(error, "pager",
             "backed fault pid=%u vector=%u reason=%u address=%x rip=%x free-pages=%u pool-cap=%u",
             uint64_t(task->process->pid), frame.vector, uint64_t(memory_fault), frame.cr2,
             frame.rip, uint64_t(memory::pages.free_pages()), vm::compressed::limit());
    const auto a = action(*task->process, signo);
    if ((task->mask & bit(signo)) || a.handler <= 1)
        terminate(*task->process, signo);
    else
        post_signal(*task->process, signo,
                    {signo,
                     memory_fault == FaultResult::backing_eof          ? int(TU_BUS_ADRERR)
                     : memory_fault == FaultResult::backing_allocation ? int(TU_BUS_OBJERR)
                     : frame.vector == 17                              ? int(TU_BUS_ADRALN)
                     : frame.vector == 21                              ? TU_SEGV_CPERR
                     : frame.vector == 14 && (frame.error & 32)        ? TU_SEGV_PKERR
                     : frame.vector == 14 && (frame.error & 1)         ? TU_SEGV_ACCERR
                                                                       : TU_SEGV_MAPERR,
                     task->process->pid, 0, frame.vector == 14 ? frame.cr2 : frame.rip},
                    task);
    x86::disable_interrupts();
    return true;
}

void return_to_user(x86::InterruptFrame& frame) {
    if (!current_task())
        debug::panic("user", "return without user task");
    auto& task = *current_task();
    auto& running = *task.thread;
    auto& p = *task.process;
    for (;;) {
        x86::enable_interrupts();
        deliver_signals(frame);
        if (!valid_context(p, frame) || !valid_shadow_stack(task.shadow_base, x86::rdmsr(0x6a7))) {
            terminate(p, TU_SIGSEGV);
            exit_task(TU_SIGSEGV, false);
        }
        sanitize(frame);
        x86::disable_interrupts();
        if (__builtin_expect(!running.bandwidth.owner, true))
            break;
        const auto deadline = workload::admit_cpu(running);
        if (!deadline)
            break;
        // No wait before IRQ nesting unwinds or while holding service or
        // VM locks. Revalidate signal delivery and CET after every sleep.
        x86::enable_interrupts();
        workload::throttle_cpu(running, deadline);
    }
    if (frame.vector != 2 && frame.vector != 8 && frame.vector != 18)
        process::execution_mode(account::Mode::user);
}
}

#include <kernel/pager.hpp>
#include <kernel/compression.hpp>
#include <kernel/clock.hpp>
#include <kernel/heap.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/memory.hpp>
#include "user_internal.hpp"
#include <kernel/terminal.hpp>
#include <kernel/x86_io.hpp>
#include <stddef.h>
#include <tunix/jump.h>
#include <tunix/cpu_clock.h>
#include <new>

namespace kernel::user {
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
constexpr uint64_t supported = (1ull << 31) - 1; // Ordinary signals; realtime queuing is deferred.

bool valid_signal(int signo) {
    return signo > 0 && signo <= 31;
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

// Called with tasks_lock held. The accepting task's wait predicate only
// examines this publication, so notifying cannot invert the task/queue locks.
void notify_acceptor(Task& task) {
    __atomic_store_n(&task.signal_wait_notified, true, __ATOMIC_RELEASE);
    task.interrupt_wait->wake_one();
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
            signo = p.stop_signal;
            notify = true;
        }
    }
    if (notify)
        send_child_event(p, 5, signo);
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
        if (!(p.pending & bit(TU_SIGALRM)))
            p.info[TU_SIGALRM] = {TU_SIGALRM, 128, 0, 0, 0}; // Kernel-generated ordinary signal.
        p.pending |= bit(TU_SIGALRM);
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
void post_signal(Process& p, int signo, const tunix_siginfo& info, Task* target) {
    if (!valid_signal(signo) || __atomic_load_n(&p.state, __ATOMIC_ACQUIRE) != State::live)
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
            for (auto* t = p.tasks; t; t = t->next)
                t->pending &=
                    ~(bit(TU_SIGSTOP) | bit(TU_SIGTSTP) | bit(TU_SIGTTIN) | bit(TU_SIGTTOU));
            if (resumed) {
                p.continue_event = true;
                p.stop_event = false;
            }
        } else if (stop_default(signo)) {
            p.pending &= ~bit(TU_SIGCONT);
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
                target->pending |= bit(signo);
                target->info[signo] = info;
            } else {
                p.pending |= bit(signo);
                p.info[signo] = info;
            }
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
        send_child_event(p, 6, TU_SIGCONT);
}

long signal_action(int signo, uintptr_t address, uintptr_t previous) {
    if (!valid_signal(signo) || signo == TU_SIGKILL || signo == TU_SIGSTOP)
        return -TU_EINVAL;
    auto& p = *current_task()->process;
    tunix_sigaction replacement{};
    constexpr uint64_t flags = TU_SA_NOCLDSTOP | TU_SA_NOCLDWAIT | TU_SA_SIGINFO | TU_SA_RESTART |
                               TU_SA_NODEFER | TU_SA_RESETHAND | TU_SA_ONSTACK;
    if (address) {
        if (!copy_from(*p.space, &replacement, address, sizeof(replacement)))
            return -TU_EFAULT;
        if ((replacement.flags & ~flags) || (replacement.mask & ~supported) ||
            (replacement.handler > 1 && (!executable(*p.space, replacement.handler) ||
                                         !executable(*p.space, replacement.restorer))))
            return -TU_EINVAL;
        replacement.mask &= ~unmaskable;
    }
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
                for (auto* t = p.tasks; t; t = t->next)
                    t->pending &= ~bit(signo);
            }
        }
    }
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
            !task.alternate_stack_size ? TU_SS_DISABLE : active ? TU_SS_ONSTACK : 0,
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

long signal_accept(uintptr_t mask, uintptr_t output, uintptr_t timeout) {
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
                       ? UINT64_MAX - 1 : UINT64_MAX - 1 - available + seconds * 1000000000 + ns;
    }

    thread::WaitQueue queue;
    InterruptWait registration(queue);
    tunix_siginfo info{};
    auto waited = thread::WaitResult::ready;
    for (;;) {
        {
            LockedIrq guard(process.tasks_lock);
            // Prefer a thread-directed instance over a process-directed one.
            auto& pending = (task.pending & selected) ? task.pending : process.pending;
            if (const auto ready = pending & selected) {
                const int signo = __builtin_ctzll(ready) + 1;
                info = &pending == &task.pending ? task.info[signo] : process.info[signo];
                pending &= ~bit(signo);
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
            }, &task, deadline, true);
    }
    if (waited != thread::WaitResult::ready)
        return waited == thread::WaitResult::timed_out ? -TU_EAGAIN
             : waited == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EINVAL;
    if (output && !copy_to(*process.space, output, &info, sizeof(info)))
        return -TU_EFAULT;
    return info.signo;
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

long signal_send(int32_t pid, int signo, int32_t tid, uint64_t incarnation) {
    if (signo < 0 || signo > 31)
        return -TU_EINVAL;
    auto& caller = *current_task();
    if (capability_mode(*caller.process) && pid != caller.process->pid)
        return -TU_EPERM;
    const auto authority = credentials(*caller.process);
    if (tid) {
        auto* target = lookup_task(pid, tid, incarnation);
        if (!target)
            return -TU_ESRCH;
        auto* p = target->process;
        if (p != caller.process && !authority.may_signal(credentials(*p)) &&
            !(signo == TU_SIGCONT && same_session(*caller.process, *p))) {
            put_task(*target);
            return -TU_EPERM;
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
                    t->pending |= bit(signo);
                    t->info[signo] = {signo, -6, caller.process->pid, 0, 0};
                    if (t->signal_wait_set & bit(signo))
                        notify_acceptor(*t);
                    else if (!(__atomic_load_n(&t->mask, __ATOMIC_ACQUIRE) & bit(signo)))
                        __atomic_store_n(&t->thread->interrupt_requested, true, __ATOMIC_RELEASE);
                }
            }
        }
        if (found && signo) {
            if (signo == TU_SIGKILL || signo == TU_SIGSTOP || signo == TU_SIGCONT)
                post_signal(*p, signo, {signo, -6, caller.process->pid, 0, 0});
            else
                wake_interruptible(*p);
        }
        put_task(*target);
        return found ? 0 : -TU_ESRCH;
    }
    if (pid > 0) {
        auto* p = lookup(pid);
        if (!p)
            return -TU_ESRCH;
        if (p != caller.process && !authority.may_signal(credentials(*p)) &&
            !(signo == TU_SIGCONT && same_session(*caller.process, *p))) {
            put(*p);
            return -TU_EPERM;
        }
        if (signo)
            post_signal(*p, signo, {signo, 0, caller.process->pid, 0, 0});
        put(*p);
        return 0;
    }
    // Group delivery succeeds when at least one selected target is permitted.
    bool found = false, allowed = false;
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
                allowed = true;
                if (signo)
                    post_signal(*p, signo, {signo, 0, caller.process->pid, 0, 0});
            }
        }
        put(*p);
    }
    return allowed ? 0 : found ? -TU_EPERM : -TU_ESRCH;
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
        !valid_range(target.rsp, 1) ||
        !executable(*p.space, target.rip)) {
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
    auto& save = *task.signal_frame;
    tunix_signal_frame user_frame;
    if (frame.rsp != save.address + 8 ||
        !copy_from(*p.space, &user_frame, save.address, sizeof(user_frame))) {
        terminate(p, TU_SIGSEGV);
        return -TU_EFAULT;
    }
    auto replacement = save.frame;
    auto* destination = reinterpret_cast<uint8_t*>(&replacement);
    const auto* source = reinterpret_cast<const uint8_t*>(&user_frame.context);
    for (size_t i = 0; i < offsetof(tunix_context, signal_mask); ++i)
        destination[offsetof(x86::InterruptFrame, r15) + i] = source[i];
    if (!valid_context(p, replacement)) {
        terminate(p, TU_SIGSEGV);
        return -TU_EFAULT;
    }
    sanitize(replacement);
    __atomic_store_n(&task.mask, user_frame.context.signal_mask & supported & ~unmaskable,
                     __ATOMIC_RELEASE);
    // User-supplied XRSTOR headers/MXCSR could fault in ring 0. The protected
    // image restores the interrupted state without trusting those encodings.
    if (x86::rdmsr(0x6a7) != save.shadow_ssp ||
        !valid_shadow_stack(task.shadow_base, save.shadow_ssp)) {
        terminate(p, TU_SIGSEGV);
        return -TU_EFAULT;
    }
    x86_xstate_restore(save.image());
    pop_signal_frame(task);
    frame = replacement;
    return long(frame.rax);
}

void deliver_signals(x86::InterruptFrame& frame) {
    auto& task = *current_task();
    auto& p = *task.process;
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
        tunix_siginfo info{};
        {
            LockedIrq guard(p.tasks_lock);
            // A sibling may have initiated a process stop/exit after our outer
            // check. Those transitions publish interrupt_requested under this
            // same lock. Never erase their wake: we could otherwise enter an
            // indefinite syscall wait and prevent whole-process quiescence.
            if (p.stopped || p.dying || task.terminate)
                continue;
            __atomic_store_n(&task.thread->interrupt_requested, false, __ATOMIC_RELEASE);
            const auto pending = (task.pending | p.pending) & ~task.mask;
            if (pending) {
                signo = __builtin_ctzll(pending) + 1;
                if (task.pending & bit(signo)) {
                    task.pending &= ~bit(signo);
                    info = task.info[signo];
                } else {
                    p.pending &= ~bit(signo);
                    info = p.info[signo];
                }
            }
        }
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
             task.syscall_number == TU_FUTEX || task.syscall_number == TU_IRQ_WAIT ||
             task.syscall_number == TU_READ || task.syscall_number == TU_WRITE ||
             task.syscall_number == TU_READV || task.syscall_number == TU_WRITEV ||
             task.syscall_number == TU_PREADV || task.syscall_number == TU_PWRITEV ||
             task.syscall_number == TU_SENDTO || task.syscall_number == TU_RECVFROM ||
             task.syscall_number == TU_SENDMSG || task.syscall_number == TU_RECVMSG ||
             task.syscall_number == TU_SERVICE_ACCEPT ||
             task.syscall_number == TU_SERVICE_CONNECT)) {
            frame.rax = task.syscall_number;
            frame.rip -= 2; // Retry the two-byte SYSCALL after sigreturn.
        }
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
        save.shadow_ssp = x86::rdmsr(0x6a7);
        if (!valid_shadow_stack(task.shadow_base, save.shadow_ssp) ||
            !ensure_shadow_push(task, save.shadow_ssp) ||
            !write_shadow_stack(*p.space, save.shadow_ssp - 8, a.restorer)) {
            terminate(p, TU_SIGSEGV);
            continue;
        }
        x86_xstate_save_full(save.image());
        // Preserve the red zone even when nesting, and make handler RSP % 16 == 8.
        const bool on_alternate = on_alternate_stack(task, frame.rsp);
        const bool start_alternate = !on_alternate && task.alternate_stack_size &&
                                     (a.flags & TU_SA_ONSTACK);
        const auto top = start_alternate ? task.alternate_stack + task.alternate_stack_size
                                         : frame.rsp;
        const auto base = on_alternate || start_alternate ? task.alternate_stack : bottom;
        if (top - base < 128 + sizeof(tunix_signal_frame) + 15 + 8) {
            terminate(p, TU_SIGSEGV);
            continue;
        }
        save.address = ((top - 128 - sizeof(tunix_signal_frame)) & ~uintptr_t(15)) - 8;
        tunix_signal_frame signal_frame{};
        signal_frame.return_address = a.restorer;
        signal_frame.info = info;
        auto* destination = reinterpret_cast<uint8_t*>(&signal_frame.context);
        const auto* source = reinterpret_cast<const uint8_t*>(&frame);
        for (size_t i = 0; i < offsetof(tunix_context, signal_mask); ++i)
            destination[i] = source[offsetof(x86::InterruptFrame, r15) + i];
        signal_frame.context.signal_mask = save.mask;
        if (!copy_to(*p.space, save.address, &signal_frame, sizeof(signal_frame))) {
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
        frame.rsi = save.address + offsetof(tunix_signal_frame, info);
        frame.rdx = save.address + offsetof(tunix_signal_frame, context);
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
    const auto memory_fault = frame.vector == 14
        ? resolve_fault_result(*task->process->space, frame.cr2, frame.error)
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
        KLOG(error, "vm", "out of memory pid=%u address=%x free-pages=%u; terminating faulting process",
             uint64_t(task->process->pid), frame.cr2, uint64_t(memory::pages.free_pages()));
        const auto pool = vm::compressed::stats();
        const auto pager = vm::pager::stats();
        KLOG(error, "pager", "pool=%u cap=%u entries=%u savings-reject=%u cap-reject=%u alloc-fail=%u scans=%u direct=%u progress=%u",
             pool.charged_bytes, vm::compressed::limit(), pool.entries, pool.rejected_savings,
             pool.rejected_capacity, pool.allocation_failures, pager.scans,
             pager.direct_attempts, pager.direct_progress);
        terminate(*task->process, TU_SIGKILL);
        x86::disable_interrupts();
        return true;
    }
    const int signo = frame.vector == 0 || frame.vector == 16 || frame.vector == 19 ? TU_SIGFPE
                      : frame.vector == 6                                           ? TU_SIGILL
                      : frame.vector == 3 || frame.vector == 1                      ? TU_SIGTRAP
                      : frame.vector == 17 || memory_fault == FaultResult::backing_eof ||
                            memory_fault == FaultResult::backing_allocation          ? TU_SIGBUS
                                                                                    : TU_SIGSEGV;
    if (signo == TU_SIGBUS)
        KLOG(error, "pager", "backed fault pid=%u vector=%u reason=%u address=%x rip=%x free-pages=%u pool-cap=%u",
             uint64_t(task->process->pid), frame.vector, uint64_t(memory_fault), frame.cr2, frame.rip,
             uint64_t(memory::pages.free_pages()), vm::compressed::limit());
    const auto a = action(*task->process, signo);
    if ((task->mask & bit(signo)) || a.handler <= 1)
        terminate(*task->process, signo);
    else
        post_signal(*task->process, signo,
                    {signo,
                     memory_fault == FaultResult::backing_eof ? int(TU_BUS_ADRERR)
                     : memory_fault == FaultResult::backing_allocation ? int(TU_BUS_OBJERR)
                     : frame.vector == 17 ? int(TU_BUS_ADRALN)
                     : frame.vector == 21                         ? TU_SEGV_CPERR
                     : frame.vector == 14 && (frame.error & 32) ? TU_SEGV_PKERR
                     : frame.vector == 14 && (frame.error & 1)  ? TU_SEGV_ACCERR
                                                                : TU_SEGV_MAPERR,
                     task->process->pid, 0, frame.vector == 14 ? frame.cr2 : frame.rip},
                    task);
    x86::disable_interrupts();
    return true;
}

void return_to_user(x86::InterruptFrame& frame) {
    if (!current_task())
        debug::panic("user", "return without user task");
    x86::enable_interrupts();
    deliver_signals(frame);
    auto& p = *current_task()->process;
    if (!valid_context(p, frame) ||
        !valid_shadow_stack(current_task()->shadow_base, x86::rdmsr(0x6a7))) {
        terminate(p, TU_SIGSEGV);
        exit_task(TU_SIGSEGV, false);
    }
    sanitize(frame);
    x86::disable_interrupts();
    if (frame.vector != 2 && frame.vector != 8 && frame.vector != 18)
        process::execution_mode(account::Mode::user);
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <kernel/clock.hpp>

namespace kernel::user {
namespace {
struct Target {
    Process* process = nullptr;
    Task* task = nullptr;

    ~Target() {
        if (task)
            put_task(*task);
        if (process)
            put(*process);
    }
};

long resolve(tunix_clock_target& identity, Target& result, bool check_permission) {
    auto& caller = *current_task()->process;
    if (identity.pid < 0 || identity.tid < 0 || (!identity.tid && identity.thread_incarnation))
        return -TU_EINVAL;
    if (!identity.pid)
        identity.pid = caller.pid;
    if (check_permission && identity.pid != caller.pid &&
        (capability_mode(caller) || confinement::active(caller)))
        return -TU_EPERM;
    auto* p = lookup(identity.pid);
    if (!p)
        return -TU_ESRCH;
    result.process = p;
    if ((identity.process_generation && identity.process_generation != p->identity.generation) ||
        __atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == State::zombie)
        return -TU_ESRCH;
    if (check_permission && p != &caller) {
        if (capability_mode(caller) || identity.tid)
            return -TU_EPERM;
        const auto source = credentials(caller), target = credentials(*p);
        const auto uid = source.user.effective;
        if (uid &&
            (uid != target.user.real || uid != target.user.effective || uid != target.user.saved))
            return -TU_EPERM;
    }
    identity.process_generation = p->identity.generation;
    if (identity.tid) {
        if (!identity.thread_incarnation)
            return -TU_EINVAL;
        result.task = lookup_task(p->pid, identity.tid, identity.thread_incarnation);
        if (!result.task)
            return -TU_ESRCH;
        LockedIrq guard(p->tasks_lock);
        if (result.task->exiting)
            return -TU_ESRCH;
    }
    return 0;
}
}

long clock_reference(uint64_t operation, uintptr_t address) {
    auto& caller = *current_task()->process;
    if (operation == TU_CLOCK_IDENTITY) {
        tunix_clock_target identity;
        {
            LockedIrq guard(caller.tasks_lock);
            auto& task = *current_task();
            identity = {caller.pid, task.tid, caller.identity.generation,
                        thread::id(*task.thread).value};
        }
        return copy_to(*caller.space, address, &identity, sizeof(identity)) ? 0 : -TU_EFAULT;
    }
    if (operation != TU_CLOCK_LOOKUP)
        return -TU_EINVAL;
    tunix_clock_target identity;
    if (!copy_from(*caller.space, &identity, address, sizeof(identity)))
        return -TU_EFAULT;
    Target target;
    if (auto error = resolve(identity, target, true))
        return error;
    if (!caller.clock_lock.lock())
        return -TU_EIO;
    auto id = caller.clocks.find(identity);
    if (!id && caller.clocks.next <= INT32_MAX) {
        const auto expired = [](tunix_clock_target saved) {
            Target old;
            return resolve(saved, old, false) == -TU_ESRCH;
        };
        caller.clocks.sweep(expired);
        id = caller.clocks.insert(identity);
        if (!id) {
            caller.clocks.sweep(expired, true);
            id = caller.clocks.insert(identity);
        }
    }
    const bool exhausted = caller.clocks.next > INT32_MAX;
    caller.clock_lock.unlock();
    return id ? id : exhausted ? -TU_EOVERFLOW : -TU_ENOMEM;
}

static void retire_clock_reference(Process& process, int32_t id) {
    if (process.clock_lock.lock()) {
        process.clocks.erase(id);
        process.clock_lock.unlock();
    }
}

static long clock_identity(Process& caller, int32_t id, tunix_clock_target& identity) {
    if (!caller.clock_lock.lock())
        return -TU_EIO;
    const auto* entry = caller.clocks.get(id);
    const bool present = entry != nullptr;
    if (entry)
        identity = entry->target;
    caller.clock_lock.unlock();
    return present ? 0 : -TU_EINVAL;
}

long referenced_timer_clock(int32_t id, Task*& task) {
    auto& caller = *current_task()->process;
    tunix_clock_target identity{};
    if (auto error = clock_identity(caller, id, identity))
        return error;
    if (identity.pid != caller.pid)
        return -TU_ENOTSUP;
    Target target;
    const auto error = resolve(identity, target, true);
    if (error == -TU_ESRCH) {
        retire_clock_reference(caller, id);
        return -TU_EINVAL;
    }
    if (error)
        return error;
    task = target.task;
    target.task = nullptr;
    return 0;
}

long referenced_clock(int32_t id, uint64_t* value) {
    auto& caller = *current_task()->process;
    tunix_clock_target identity{};
    if (auto error = clock_identity(caller, id, identity))
        return error;
    Target target;
    const auto error = resolve(identity, target, true);
    if (error == -TU_ESRCH) {
        retire_clock_reference(caller, id);
        return -TU_EINVAL;
    }
    if (error)
        return error;
    if (!value)
        return 0;
    account::Usage usage;
    const bool sampled = target.task ? thread::usage_times(*target.task->thread, usage)
                                     : process::usage_times(*target.process->kernel_owner, usage);
    if (!sampled)
        return -TU_EIO;
    if (usage.overflow || UINT64_MAX - usage.user < usage.kernel)
        return -TU_EOVERFLOW;
    *value = usage.user + usage.kernel;
    if (!caller.clock_lock.lock())
        return -TU_EIO;
    const bool present = caller.clocks.observe(id, *value);
    caller.clock_lock.unlock();
    return present ? 0 : -TU_EINVAL; // All temporary pins retire before syscall copyout.
}
}

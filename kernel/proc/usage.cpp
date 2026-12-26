// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <kernel/clock.hpp>
#include <tunix/usage.h>

namespace kernel::user {
namespace {
bool self_times(unsigned kind, account::Usage& out) {
    auto& task = *current_task();
    if (kind == TU_USAGE_PROCESS)
        return process::usage_times(*task.process->kernel_owner, out);
    // A current-thread sample cannot migrate or be interrupted during its read.
    x86::IrqGuard guard;
    account::Times value;
    if (!task.thread->cpu_time.read(clock::now(), value))
        return false;
    out = {value.user, value.kernel};
    return true;
}
}

long usage_query(uintptr_t address) {
    auto& caller = *current_task()->process;
    tunix_usage out;
    if (!copy_from(*caller.space, &out, address, sizeof(out)))
        return -TU_EFAULT;
    if (out.version != TU_USAGE_VERSION || out.bytes != sizeof(out) || out.reserved ||
        out.kind > TU_USAGE_THREAD)
        return -TU_EINVAL;
    const auto kind = out.kind;
    out = {TU_USAGE_VERSION, sizeof(out), kind, 0, 0, clock::resolution_ns(), 0, 0, 0, 0};
    account::Usage self;
    if (!self_times(kind, self))
        return -TU_EIO; // Invalid internal context; publication contention uses RPC.
    if (self.overflow)
        return -TU_EOVERFLOW;
    out.user_ns = self.user;
    out.kernel_ns = self.kernel;
    if (kind == TU_USAGE_PROCESS) {
        const auto children = collected_usage(caller);
        if (children.overflow)
            return -TU_EOVERFLOW;
        out.children_user_ns = children.user;
        out.children_kernel_ns = children.kernel;
    }
    out.sampled_ns = clock::now();
    // No owner/registry lock survives into faultable copyout.
    return copy_to(*caller.space, address, &out, sizeof(out)) ? 0 : -TU_EFAULT;
}

// Linux x86-64 rusage. Only time is currently measured per process. Keep
// the unmaintained counters zero, including the reserved legacy fields.
static long copy_usage(uintptr_t address, const account::Usage& usage) {
    struct Usage {
        int64_t user_sec, user_us, system_sec, system_us;
        int64_t counters[14];
    };

    static_assert(sizeof(Usage) == 144);
    if (usage.overflow)
        return -TU_EOVERFLOW;
    const Usage record{int64_t(usage.user / 1000000000),
                       int64_t(usage.user % 1000000000 / 1000),
                       int64_t(usage.kernel / 1000000000),
                       int64_t(usage.kernel % 1000000000 / 1000),
                       {}};
    return copy_to(*current_task()->process->space, address, &record, sizeof(record)) ? 0
                                                                                      : -TU_EFAULT;
}

long linux_usage(int who, uintptr_t address) {
    if (who == -1) // RUSAGE_CHILDREN
        return copy_usage(address, collected_usage(*current_task()->process));
    if (who != 0 && who != 1)
        return -TU_EINVAL;
    account::Usage self;
    if (!self_times(who ? TU_USAGE_THREAD : TU_USAGE_PROCESS, self))
        return -TU_EIO;
    return copy_usage(address, self);
}

long linux_child_usage(Process& child, bool exited, uintptr_t address) {
    account::Usage value;
    if (exited)
        value = child.final_usage;
    else if (!process::usage_times(*child.kernel_owner, value))
        return -TU_EIO;
    value.add(collected_usage(child));
    return copy_usage(address, value);
}

long linux_times(uintptr_t address) {
    constexpr uint64_t tick = 10000000; // Linux x86-64 USER_HZ = 100.
    if (address) {
        account::Usage self;
        if (!self_times(TU_USAGE_PROCESS, self))
            return -TU_EIO;
        auto& process = *current_task()->process;
        const auto children = collected_usage(process);
        if (self.overflow || children.overflow)
            return -TU_EOVERFLOW;
        const uint64_t ticks[]{self.user / tick, self.kernel / tick, children.user / tick,
                               children.kernel / tick};
        if (!copy_to(*process.space, address, ticks, sizeof(ticks)))
            return -TU_EFAULT;
    }
    return long(clock::now() / tick);
}

long cpu_clock(unsigned kind, uint64_t& value) {
    account::Usage self;
    if (!self_times(kind == TU_CLOCK_PROCESS_CPUTIME ? TU_USAGE_PROCESS : TU_USAGE_THREAD, self))
        return -TU_EIO;
    if (self.overflow || UINT64_MAX - self.user < self.kernel)
        return -TU_EOVERFLOW;
    value = self.user + self.kernel;
    return 0;
}
}

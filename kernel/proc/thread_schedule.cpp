// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include "priority_inheritance.hpp"
#include <kernel/tuning.hpp>

namespace kernel::user {

uint32_t fair_nice_weight(int value) {
    // Match the Linux nice table. A +5 adjustment is approximately a 3:1
    // reduction in fair service, with unity at nice zero.
    static constexpr uint32_t weights[] = {
        88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
        9548,  7620,  6100,  4904,  3906,  3121,  2501,  1991,  1586,  1277,
        1024,  820,   655,   526,   423,   335,   272,   215,   172,   137,
        110,   87,    70,    56,    45,    36,    29,    23,    18,    15,
    };
    return weights[value + 20];
}

namespace {
long priority_for(Process& target, bool mutate, bool relative, int value, bool admin, uint32_t uid,
                  bool filter_uid, uint32_t selected_uid) {
    if (mutate && !target.fair_controls.lock())
        return -TU_EBUSY;
    long result;
    bool changed = false;
    int nice;
    {
        LockedIrq guard(target.authority_lock);
        const auto user = target.credentials.user;
        const auto state = __atomic_load_n(&target.state, __ATOMIC_ACQUIRE);
        nice = target.fair_nice;
        const auto requested = int64_t(value) + (relative ? nice : 0);
        const int next = requested < -20 ? -20 : requested > 19 ? 19 : int(requested);
        if (state != State::live || (filter_uid && user.real != selected_uid))
            result = -TU_ESRCH;
        else if (!mutate)
            result = 20 - nice;
        else if (!admin && uid != user.real && uid != user.effective)
            result = -TU_EPERM;
        else if (!admin && next < nice && uint64_t(20 - next) > target.resource_limits.nice.current)
            result = -TU_EACCES;
        else {
            changed = next != nice;
            nice = target.fair_nice = next;
            result = relative ? 20 - nice : 0;
        }
    }
    if (changed) {
        // Publication and unlink both take this sleepable gate. Each queue
        // mutation has its own short IRQ exclusion; no scan masks IRQs.
        const auto weight = fair_nice_weight(nice);
        for (auto* task = target.tasks; task; task = task->next)
            thread::set_fair_weight(*task->thread, weight);
    }
    if (mutate)
        target.fair_controls.unlock();
    return result;
}
}

long fair_priority(unsigned operation, unsigned which, uint32_t who, int value) {
    if (operation > TU_PRIO_ADJUST || which > TU_PRIO_USER || (operation == TU_PRIO_GET && value) ||
        (operation == TU_PRIO_ADJUST && (which != TU_PRIO_PROCESS || who)) ||
        (which != TU_PRIO_USER && who > INT32_MAX))
        return -TU_EINVAL;
    const bool mutate = operation != TU_PRIO_GET;
    if (mutate && !TUNIX_SCHED_EEVDF)
        return -TU_ENOTSUP;
    auto& self = *current_task()->process;
    const auto identity = credentials(self).user;
    const bool admin = may_administer_machine(self);
    if ((capability_mode(self) || confinement::active(self)) &&
        (which != TU_PRIO_PROCESS || (who && who != uint32_t(self.pid))))
        return -TU_EPERM;
    const bool relative = operation == TU_PRIO_ADJUST;
    if (which == TU_PRIO_PROCESS) {
        const bool foreign = who && who != uint32_t(self.pid);
        auto* target = foreign ? lookup(int32_t(who)) : &self;
        if (!target)
            return -TU_ESRCH;
        const auto result =
            priority_for(*target, mutate, relative, value, admin, identity.effective, false, 0);
        if (foreign)
            put(*target);
        return result;
    }

    if (!who) {
        if (which == TU_PRIO_PGRP)
            who = uint32_t(__atomic_load_n(&self.group, __ATOMIC_ACQUIRE));
        else
            who = identity.real;
    }
    ProcessCursor cursor(which == TU_PRIO_PGRP ? int32_t(who) : 0);
    long best = -TU_ESRCH, error = 0;
    while (auto* target = cursor.next()) {
        const auto result = priority_for(*target, mutate, false, value, admin, identity.effective,
                                         which == TU_PRIO_USER, who);
        put(*target);
        if (result >= 0 && result > best)
            best = result;
        else if (result < 0 && result != -TU_ESRCH && !error)
            error = result;
    }
    return error ? error : best;
}

long decode_schedule(const tunix_sched_param& raw, thread::Scheduling& schedule) {
    using enum thread::Policy;
    switch (raw.policy) {
    case TU_SCHED_OTHER:
        if (raw.priority)
            return -TU_EINVAL;
        schedule = {};
        return 0;
    case TU_SCHED_FIFO:
    case TU_SCHED_RR:
        if (raw.priority < TU_SCHED_RT_MIN || raw.priority > TU_SCHED_RT_MAX)
            return -TU_EINVAL;
        if (!TUNIX_SCHED_EEVDF)
            return -TU_ENOTSUP;
        schedule = {raw.policy == TU_SCHED_FIFO ? fifo : round_robin, unsigned(raw.priority)};
        return 0;
    default:
        return -TU_EINVAL;
    }
}

long thread_schedule(uint64_t operation, uintptr_t argument) {
    if (operation == TU_SCHED_MIN || operation == TU_SCHED_MAX) {
        thread::Scheduling supported;
        if (argument > INT32_MAX)
            return -TU_EINVAL;
        if (argument == TU_SCHED_OTHER)
            return 0;
        if (const auto error = decode_schedule({int32_t(argument), TU_SCHED_RT_MIN}, supported))
            return error;
        return operation == TU_SCHED_MIN ? TU_SCHED_RT_MIN : TU_SCHED_RT_MAX;
    }
    const bool process_target = operation & TU_SCHED_PROCESS;
    operation &= ~uint64_t(TU_SCHED_PROCESS);
    const bool interval = process_target && operation == TU_SCHED_INTERVAL;
    const bool latency = operation == TU_SCHED_GET_LATENCY || operation == TU_SCHED_SET_LATENCY;
    if (operation > TU_SCHED_SET_PRIORITY && !interval && !latency)
        return -TU_EINVAL;

    auto& self = *current_task();
    auto& process = *self.process;
    tunix_thread_schedule request{};
    if (!copy_from(*process.space, &request, argument, sizeof(request)))
        return -TU_EFAULT;

    const auto& id = request.target;
    const bool current = !id.pid && !id.tid && !id.process_generation && !id.thread_incarnation;
    const bool foreign = id.pid && id.pid != process.pid;
    if (process_target) {
        if (id.pid < 0 || id.tid || id.process_generation || id.thread_incarnation)
            return -TU_EINVAL;
    } else if (!current) {
        if (id.pid <= 0 || id.tid <= 0 || !id.process_generation || !id.thread_incarnation)
            return -TU_EINVAL;
        if (foreign)
            return -TU_EPERM;
        if (id.process_generation != process.identity.generation)
            return -TU_ESRCH;
    }

    if (latency) {
        const bool set = operation == TU_SCHED_SET_LATENCY;
        if (foreign || (process_target && !current))
            return -TU_EPERM;
        if (request.parameters.priority || (set ? request.parameters.policy < TU_LATENCY_AUTO ||
                                                      request.parameters.policy > TU_LATENCY_BATCH
                                                : request.parameters.policy != 0))
            return -TU_EINVAL;
        if (!TUNIX_SCHED_EEVDF && set)
            return -TU_ENOTSUP;
        if (process_target) {
            LockedIrq authority(process.authority_lock);
            if (set)
                process.default_latency = unsigned(request.parameters.policy);
            else
                request.parameters.policy = int32_t(process.default_latency);
        } else {
            auto* target = current ? &self : lookup_task(id.pid, id.tid, id.thread_incarnation);
            if (!target)
                return -TU_ESRCH;
            const auto result =
                set ? thread::set_latency_hint(*target->thread, unsigned(request.parameters.policy))
                    : thread::get_latency_hint(*target->thread);
            if (!current)
                put_task(*target);
            if (result < 0)
                return result;
            if (!set)
                request.parameters.policy = int32_t(result);
        }
        return set || copy_to(*process.space, argument, &request, sizeof(request)) ? 0 : -TU_EFAULT;
    }

    thread::Scheduling schedule;
    if (operation == TU_SCHED_SET) {
        if (const auto error = decode_schedule(request.parameters, schedule))
            return error;
    } else if (operation == TU_SCHED_SET_PRIORITY) {
        if (request.parameters.policy || request.parameters.priority < 0 ||
            request.parameters.priority > TU_SCHED_RT_MAX)
            return -TU_EINVAL;
        schedule.priority = unsigned(request.parameters.priority);
    }
    const bool mutate = operation == TU_SCHED_SET || operation == TU_SCHED_SET_PRIORITY;
    if (schedule.priority || (foreign && mutate)) {
        if (!may_administer_machine(process))
            return -TU_EPERM;
    } else if (foreign && (capability_mode(process) || confinement::active(process)))
        return -TU_EPERM;

    // The leader occupies the PID's slot. Lookup acquires a lease on the
    // exact task in one registry visit, including through PID reuse or exec.
    auto* target =
        current ? &self
                : lookup_task(id.pid, process_target ? id.pid : id.tid, id.thread_incarnation);
    if (!target)
        return -TU_ESRCH;
    bool exiting;
    {
        LockedIrq guard(target->process->tasks_lock);
        exiting = target->exiting;
    }
    long result = exiting ? -TU_ESRCH : 0;
    if (!result && foreign && !mutate && !may_administer_machine(process)) {
        const auto uid = credentials(process).user.effective;
        const auto target_user = credentials(*target->process).user;
        if (uid != target_user.real || uid != target_user.effective || uid != target_user.saved)
            result = -TU_EPERM;
    }
    if (!result) {
        if (!mutate)
            result = thread::get_scheduling(*target->thread, schedule);
        else {
            using enum thread::SchedulingChange;
            const auto change = operation == TU_SCHED_SET ? policy_and_priority
                                : process_target          ? process_priority
                                                          : thread_priority;
            result = thread::set_scheduling(*target->thread, schedule, change);
            if (!result)
                inheritance::reprioritize(*target);
        }
    }
    if (!current)
        put_task(*target);
    if (result || mutate)
        return result;

    using enum thread::Policy;
    if (interval) {
        if (schedule.policy == round_robin)
            return long(thread::realtime_quantum_ns);
        if (schedule.policy == fifo)
            return 0;
        return TUNIX_SCHED_EEVDF ? long(tuning::get(tuning::scheduler_request)) : 5000000;
    }
    const int policy = schedule.policy == fifo          ? TU_SCHED_FIFO
                       : schedule.policy == round_robin ? TU_SCHED_RR
                                                        : TU_SCHED_OTHER;
    request.parameters = {policy, int32_t(schedule.priority)};
    return copy_to(*process.space, argument, &request, sizeof(request)) ? 0 : -TU_EFAULT;
}

}

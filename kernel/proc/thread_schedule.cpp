#include "user_internal.hpp"
#include "priority_inheritance.hpp"
#include <kernel/tuning.hpp>

namespace kernel::user {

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
    if (operation > TU_SCHED_SET_PRIORITY && !interval)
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
    } else if (foreign && capability_mode(process))
        return -TU_EPERM;

    // The leader occupies the PID's slot. Lookup acquires a lease on the
    // exact task in one registry visit, including through PID reuse or exec.
    auto* target = current ? &self : lookup_task(id.pid, process_target ? id.pid : id.tid,
                                                id.thread_incarnation);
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
                                : process_target ? process_priority : thread_priority;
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
    const int policy = schedule.policy == fifo ? TU_SCHED_FIFO
                       : schedule.policy == round_robin ? TU_SCHED_RR : TU_SCHED_OTHER;
    request.parameters = {policy, int32_t(schedule.priority)};
    return copy_to(*process.space, argument, &request, sizeof(request)) ? 0 : -TU_EFAULT;
}

}

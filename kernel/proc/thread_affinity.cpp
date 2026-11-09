#include "user_internal.hpp"
#include <tunix/affinity.h>

namespace kernel::user {

long thread_affinity(uint64_t operation, uintptr_t address) {
    if (operation != TU_AFFINITY_GET && operation != TU_AFFINITY_SET)
        return -TU_EINVAL;
    auto& self = *current_task();
    auto& process = *self.process;
    tunix_thread_affinity request{};
    if (!copy_from(*process.space, &request, address, sizeof(request)))
        return -TU_EFAULT;

    const auto& id = request.target;
    const bool current = !id.pid && !id.tid && !id.process_generation &&
                         !id.thread_incarnation;
    if (!current && (id.pid <= 0 || id.tid <= 0 || !id.process_generation ||
                     !id.thread_incarnation))
        return -TU_EINVAL;
    // Check authority independently of observational clock-reference policy.
    // Even root cannot address another process through this initial operation.
    if (!current && id.pid != process.pid)
        return -TU_EPERM;
    if (!current && id.process_generation != process.identity.generation)
        return -TU_ESRCH;
    if (operation == TU_AFFINITY_SET &&
        (request.allowed || !request.mask || (request.mask & ~process.allowed_cpus)))
        return -TU_EINVAL;

    auto* target = current ? &self : lookup_task(id.pid, id.tid, id.thread_incarnation);
    if (!target)
        return -TU_ESRCH;
    // The indexed lease prevents task and kernel-thread reclamation. Do not
    // hold registry/tasks locks across scheduler handoff or a faulting copyout.
    bool exiting;
    {
        LockedIrq guard(process.tasks_lock);
        exiting = target->exiting;
    }
    long result = exiting ? -TU_ESRCH : 0;
    if (!result && operation == TU_AFFINITY_SET)
        result = thread::set_affinity(*target->thread, request.mask) ? 0 : -TU_ESRCH;
    if (!result && operation == TU_AFFINITY_GET) {
        request.mask = thread::requested_affinity(*target->thread);
        request.allowed = process.allowed_cpus;
    }
    if (!current)
        put_task(*target);
    if (!result && operation == TU_AFFINITY_GET &&
        !copy_to(*process.space, address, &request, sizeof(request)))
        result = -TU_EFAULT;
    return result;
}

}

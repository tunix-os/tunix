// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <tunix/affinity.h>

namespace kernel::user {

long thread_affinity(uint64_t operation, uintptr_t address) {
    const bool wide = operation == TU_AFFINITY_GET_WORDS || operation == TU_AFFINITY_SET_WORDS;
    if (!wide && operation != TU_AFFINITY_GET && operation != TU_AFFINITY_SET)
        return -TU_EINVAL;
    auto& self = *current_task();
    auto& process = *self.process;
    tunix_thread_affinity request{};
    tunix_thread_affinity_words words{};
    if (wide) {
        if (!copy_from(*process.space, &words, address, sizeof(words)))
            return -TU_EFAULT;
        request.target = words.target;
    } else if (!copy_from(*process.space, &request, address, sizeof(request)))
        return -TU_EFAULT;

    const auto& id = request.target;
    const bool current = !id.pid && !id.tid && !id.process_generation && !id.thread_incarnation;
    if (!current &&
        (id.pid <= 0 || id.tid <= 0 || !id.process_generation || !id.thread_incarnation))
        return -TU_EINVAL;
    // Check authority independently of observational clock-reference policy.
    // Even root cannot address another process through this initial operation.
    if (!current && id.pid != process.pid)
        return -TU_EPERM;
    if (!current && id.process_generation != process.identity.generation)
        return -TU_ESRCH;
    if (operation == TU_AFFINITY_SET &&
        (request.allowed || !request.mask || (request.mask & ~process.allowed_cpus[0])))
        return -TU_EINVAL;

    x86::CpuBitmap snapshot;
    const size_t count = process.allowed_cpus.words();
    if (wide) {
        if (!words.bytes || words.bytes % sizeof(uint64_t) ||
            (operation == TU_AFFINITY_GET_WORDS && words.bytes / sizeof(uint64_t) < count))
            return -TU_EINVAL;
        if (!snapshot.configure(count * 64))
            return -TU_ENOMEM;
        if (operation == TU_AFFINITY_SET_WORDS) {
            for (size_t i = 0; i < count && i < words.bytes / sizeof(uint64_t); ++i) {
                uint64_t value;
                if (words.address > UINTPTR_MAX - 8 * i ||
                    !copy_from(*process.space, &value, words.address + 8 * i, sizeof(value)))
                    return -TU_EFAULT;
                if (value & ~process.allowed_cpus[i])
                    return -TU_EINVAL;
                snapshot.store(i, value);
            }
            if (!snapshot.any())
                return -TU_EINVAL;
        }
    }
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
        request.allowed = process.allowed_cpus[0];
    }
    if (!result && operation == TU_AFFINITY_SET_WORDS)
        result = thread::set_affinity(*target->thread, snapshot) ? 0 : -TU_ESRCH;
    if (!result && operation == TU_AFFINITY_GET_WORDS)
        thread::requested_affinity(*target->thread, snapshot);
    if (!current)
        put_task(*target);
    if (!result && operation == TU_AFFINITY_GET &&
        !copy_to(*process.space, address, &request, sizeof(request)))
        result = -TU_EFAULT;
    if (!result && operation == TU_AFFINITY_GET_WORDS) {
        for (size_t i = 0; i < count; ++i) {
            const auto value = snapshot[i];
            if (words.address > UINTPTR_MAX - 8 * i ||
                !copy_to(*process.space, words.address + 8 * i, &value, sizeof(value)))
                return -TU_EFAULT;
        }
        return count * sizeof(uint64_t);
    }
    return result;
}

}

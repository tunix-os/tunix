// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include "internal.hpp"
#include <kernel/clock.hpp>
#include <kernel/heap.hpp>
#include <kernel/smp.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/file_cache.hpp>
#include <new>

namespace kernel::user {
long system_query(uintptr_t address) {
    auto& caller = *current_task()->process;
    if (capability_mode(caller))
        return -TU_EPERM;
    uint32_t header[2];
    if (!copy_from(*caller.space, header, address, sizeof(header)))
        return -TU_EFAULT;
    tunix_system_info_v4 query{};
    const size_t sizes[] = {sizeof(tunix_system_info), sizeof(tunix_system_info_v2),
                            sizeof(tunix_system_info_v3), sizeof(query)};
    const auto version = header[0];
    if (!version || version > 4 || header[1] != sizes[version - 1])
        return -TU_EINVAL;
    if (version == 4) {
        if (!copy_from(*caller.space, &query, address, sizeof(query)))
            return -TU_EFAULT;
        if (query.reserved || query.version != 4 || query.bytes != sizeof(query))
            return -TU_EINVAL;
    }
    query.sampled_ns = clock::now();
    query.online_cpus = smp::online_count();
    if (version < 4 && query.online_cpus > TU_SYSTEM_INFO_CPUS)
        return -TU_EOVERFLOW;
    query.page_bytes = 4096;
    query.free_pages = memory::pages.free_pages();
    query.cached_pages = memory::cached_frames();
    if (version >= 3) {
        query.managed_pages = memory::pages.managed_pages();
        query.file_cache_pages = cache::backing_pages();
        const auto available = query.free_pages + query.cached_pages + query.file_cache_pages;
        query.available_pages = available < query.managed_pages ? available : query.managed_pages;
    }
    auto sample = [&](unsigned cpu, tunix_cpu_info& info, tunix_cpu_times& times) {
        info.cpu = cpu;
        if (process::cpu_execution_time(cpu, query.sampled_ns, info.scheduled_ns))
            info.valid |= TU_CPU_SCHEDULED_VALID;
        account::Times time;
        if (version >= 2 && process::cpu_times(cpu, query.sampled_ns, time)) {
            times = {time.user, time.kernel, time.irq, time.idle};
            info.valid |= TU_CPU_MODES_VALID;
        }
    };
    if (version == 4) {
        const unsigned remaining =
            query.first_cpu < query.online_cpus ? query.online_cpus - query.first_cpu : 0;
        query.count = remaining < query.capacity ? remaining : query.capacity;
        if (query.count && query.rows > UINTPTR_MAX - sizeof(tunix_cpu_sample) * query.count)
            return -TU_EFAULT;
        // Batch copies bound kernel stack use independently of the caller's capacity.
        for (unsigned offset = 0; offset < query.count;) {
            tunix_cpu_sample rows[16]{};
            unsigned n = 0;
            for (; n < 16 && n < query.count - offset; ++n)
                sample(query.first_cpu + offset + n, rows[n].info, rows[n].times);
            if (!copy_to(*caller.space, query.rows + offset * sizeof(*rows), rows,
                         n * sizeof(*rows)))
                return -TU_EFAULT;
            offset += n;
        }
        return copy_to(*caller.space, address, &query, sizeof(query)) ? 0 : -TU_EFAULT;
    }

    tunix_system_info_v3 buffer{};
    auto& out = buffer.v2.base;
    out.version = version;
    out.bytes = header[1];
    out.sampled_ns = query.sampled_ns;
    out.free_pages = query.free_pages;
    out.cached_pages = query.cached_pages;
    out.online_cpus = query.online_cpus;
    out.page_bytes = query.page_bytes;
    buffer.managed_pages = query.managed_pages;
    buffer.file_cache_pages = query.file_cache_pages;
    buffer.available_pages = query.available_pages;
    for (unsigned cpu = 0; cpu < out.online_cpus; ++cpu)
        sample(cpu, out.cpus[cpu], buffer.v2.times[cpu]);
    return copy_to(*caller.space, address, &buffer, out.bytes) ? 0 : -TU_EFAULT;
}

namespace {
tunix_process_info& base_record(tunix_process_info& out) {
    return out;
}

tunix_process_info& base_record(tunix_process_info_v2& out) {
    return out.base;
}

tunix_process_info& base_record(tunix_process_info_v3& out) {
    return out.base.base;
}

tunix_process_info& base_record(tunix_process_info_v4& out) {
    return out.base.base.base;
}

template <class Record> tunix_process_info_v3* metadata(Record&) {
    return nullptr;
}

tunix_process_info_v3* metadata(tunix_process_info_v3& out) {
    return &out;
}

tunix_process_info_v3* metadata(tunix_process_info_v4& out) {
    return &out.base;
}

void sample_time(tunix_process_info&, process::Process&, uint64_t) {}

void sample_time(tunix_process_info_v2& out, process::Process& owner, uint64_t now) {
    account::Times time;
    if (process::execution_times(owner, now, time)) {
        out.user_ns = time.user;
        out.kernel_ns = time.kernel;
        out.irq_ns = time.irq;
        out.base.valid |= TU_PROCESS_CPU_VALID;
    }
}

void sample_memory(tunix_process_info&, const Space&) {}

void sample_memory(tunix_process_info_v2& out, const Space& space) {
    out.resident_bytes = space.resident_pages() * 4096;
    out.base.valid |= TU_PROCESS_RSS_VALID;
}

void sample_time(tunix_process_info_v3& out, process::Process& owner, uint64_t now) {
    sample_time(out.base, owner, now);
}

void sample_memory(tunix_process_info_v3& out, const Space& space) {
    sample_memory(out.base, space);
}

void sample_time(tunix_process_info_v4& out, process::Process& owner, uint64_t now) {
    sample_time(out.base, owner, now);
}

void sample_memory(tunix_process_info_v4& out, const Space& space) {
    sample_memory(out.base, space);
    out.paged_bytes = __atomic_load_n(&space.paged_count, __ATOMIC_RELAXED) * 4096;
    out.base.base.base.valid |= TU_PROCESS_PAGED_VALID;
}

// Bounded scan under membership protection. A runnable witness is sufficient;
// an incomplete all-sleeping scan is unknown, never a fabricated sleeping state.
void sample_run_state(tunix_process_info_v3& out, Process& p) {
    auto* task = p.tasks;
    unsigned budget = 32;
    bool sleeping = true;
    for (; task && budget--; task = task->next) {
        if (!__atomic_load_n(&task->visible, __ATOMIC_ACQUIRE)) {
            sleeping = false;
            continue;
        }
        const auto state = __atomic_load_n(&task->thread->state, __ATOMIC_ACQUIRE);
        if (state == thread::State::ready || state == thread::State::running ||
            state == thread::State::yielding) {
            out.run_state = TU_PROCESS_RUNNABLE;
            out.base.base.valid |= TU_PROCESS_RUN_STATE_VALID;
            return;
        }
        if (state != thread::State::sleeping)
            sleeping = false;
    }
    if (!task && sleeping && p.live_tasks) {
        out.run_state = TU_PROCESS_SLEEPING;
        out.base.base.valid |= TU_PROCESS_RUN_STATE_VALID;
    }
}

template <class Query, unsigned Version> long query_version(uintptr_t address) {

    auto& caller = *current_task()->process;
    // A fixed-size bounce buffer bounds memory and keeps copyout outside every
    // process/VM lock. On EFAULT the user buffer may have been partially written.
    auto* buffer = static_cast<Query*>(memory::allocate(sizeof(Query), alignof(Query)));
    if (!buffer)
        return -TU_ENOMEM;

    struct Free {
        void* p;

        ~Free() {
            memory::deallocate(p);
        }
    } free{buffer};

    if (!copy_from(*caller.space, buffer, address, sizeof(*buffer)))
        return -TU_EFAULT;
    if (buffer->version != Version || buffer->bytes != sizeof(*buffer) || buffer->pid < 0 ||
        buffer->after == UINT64_MAX || buffer->reserved[0] || buffer->reserved[1])
        return -TU_EINVAL;
    const bool self_only = capability_mode(caller) ||
                           (confinement::active(caller) &&
                            (!caller.domain || !confinement::allows(caller, TU_ALLOW_DOMAIN_INFO)));
    if (self_only && buffer->pid != caller.pid)
        return -TU_EPERM;
    const auto after = buffer->after;
    const auto limit = buffer->limit;
    const auto pid = buffer->pid;
    *buffer = {};
    buffer->version = Version;
    buffer->bytes = sizeof(*buffer);
    buffer->after = after;
    buffer->limit = limit;
    buffer->pid = pid;
    while (buffer->count < TU_PROCESS_INFO_BATCH) {
        auto& record = buffer->records[buffer->count];
        auto& out = base_record(record);
        auto* p = observed_process(buffer->after, buffer->limit, pid, out, metadata(record));
        if (!p)
            break;
        buffer->after = out.incarnation;
        out.sampled_ns = clock::now();
        if (process::execution_time(*p->kernel_owner, out.sampled_ns, out.scheduled_ns))
            out.valid |= TU_PROCESS_TIME_VALID;
        sample_time(record, *p->kernel_owner, out.sampled_ns);
        {
            LockedIrq guard(p->authority_lock);
            out.ruid = p->credentials.user.real;
            out.euid = p->credentials.user.effective;
            out.rgid = p->credentials.group.real;
            out.egid = p->credentials.group.effective;
        }
        {
            LockedIrq guard(p->tasks_lock);
            const auto state = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
            out.state = state == State::zombie    ? TU_PROCESS_ZOMBIE
                        : state == State::exiting ? TU_PROCESS_EXITING
                        : p->stopped              ? TU_PROCESS_STOPPED
                                                  : TU_PROCESS_LIVE;
            out.threads = p->live_tasks;
            if (auto* extra = metadata(record))
                sample_run_state(*extra, *p);
        }
        // Never wait on another process's exec just to observe it.
        // Unavailable fields remain zero with their validity bit clear.
        if (p->image_lock.try_lock()) {
            out.image_epoch = p->image_epoch;
            __builtin_memcpy(out.name, p->observed_name, sizeof(out.name));
            out.valid |= TU_PROCESS_NAME_VALID;
            if (auto* extra = metadata(record)) {
                uint32_t uid;
                {
                    LockedIrq guard(caller.authority_lock);
                    uid = caller.credentials.user.effective;
                }
                // Recheck target credentials while holding its image lock so an
                // exec cannot mix new arguments with old disclosure authority.
                LockedIrq guard(p->authority_lock);
                const auto& target = p->credentials.user;
                if (p == &caller || uid == 0 ||
                    (!p->secure_exec && uid == target.real && uid == target.effective &&
                     uid == target.saved)) {
                    __builtin_memcpy(extra->args, p->observed_args, sizeof(extra->args));
                    out.valid |= p->observed_args_flags;
                }
            }
            if (p->space && p->space->topology.lock()) {
                out.virtual_bytes = p->space->regions.bytes();
                out.backing_bytes = __atomic_load_n(&p->space->page_count, __ATOMIC_RELAXED) * 4096;
                out.valid |= TU_PROCESS_MEMORY_VALID;
                sample_memory(record, *p->space);
                p->space->topology.unlock();
            }
            p->image_lock.unlock();
        }
        put(*p);
        ++buffer->count;
        if (pid)
            break;
    }
    return copy_to(*caller.space, address, buffer, sizeof(*buffer)) ? 0 : -TU_EFAULT;
}
} // namespace

long process_query(uintptr_t address) {
    uint32_t header[2];
    if (!copy_from(*current_task()->process->space, header, address, sizeof(header)))
        return -TU_EFAULT;
    if (header[0] == 1 && header[1] == sizeof(struct tunix_process_query))
        return query_version<struct tunix_process_query, 1>(address);
    if (header[0] == 2 && header[1] == sizeof(struct tunix_process_query_v2))
        return query_version<struct tunix_process_query_v2, 2>(address);
    if (header[0] == 3 && header[1] == sizeof(struct tunix_process_query_v3))
        return query_version<struct tunix_process_query_v3, 3>(address);
    if (header[0] == 4 && header[1] == sizeof(struct tunix_process_query_v4))
        return query_version<struct tunix_process_query_v4, 4>(address);
    return -TU_EINVAL;
}
}

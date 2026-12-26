// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <kernel/heap.hpp>
#include <kernel/frame_cache.hpp>
#include <new>
#include <kernel/scheduler_stats.hpp>
#include <kernel/smp.hpp>
#include <kernel/tuning.hpp>

namespace kernel::user {
struct UserAccount {
    ObjectNode node;
    SpinLock lock;
    unsigned references = 1; // Protected by accounts_lock, never resurrected.
    ResourceCounters usage;
    uint64_t queued_signals = 0;
    uint64_t message_queue_bytes = 0;
    uint64_t pipe_pages = 0;
    unsigned inotify_instances = 0, inotify_watches = 0;
    task_resource::Ticket charge;
};

namespace {
SpinLock accounts_lock;
ObjectIndex accounts;

UserAccount* find_account(uint32_t uid) {
    LockedIrq guard(accounts_lock);
    auto* node = accounts.find(uint64_t(uid) + 1);
    if (!node)
        return nullptr;
    auto* account = static_cast<UserAccount*>(node->object);
    if (account->references == UINT32_MAX)
        debug::panic("resource", "account reference overflow");
    ++account->references;
    return account;
}

void put_account(UserAccount* account) {
    if (!account)
        return;
    {
        LockedIrq guard(accounts_lock);
        if (--account->references)
            return;
        if (!accounts.remove(account->node))
            debug::panic("resource", "missing account");
    }
    auto charge = static_cast<task_resource::Ticket&&>(account->charge);
    memory::deallocate(account);
}

UserAccount* get_account(uint32_t uid) {
    if (auto* existing = find_account(uid))
        return existing;
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(UserAccount)) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(UserAccount), alignof(UserAccount));
    if (!storage)
        return nullptr;
    auto* candidate = new (storage) UserAccount;
    UserAccount* result = candidate;
    {
        LockedIrq guard(accounts_lock);
        if (auto* node = accounts.find(uint64_t(uid) + 1)) {
            result = static_cast<UserAccount*>(node->object);
            if (result->references == UINT32_MAX)
                debug::panic("resource", "account reference overflow");
            ++result->references;
        } else {
            accounts.insert(candidate->node, uint64_t(uid) + 1, candidate);
        }
    }
    if (result != candidate)
        memory::deallocate(candidate);
    else {
        // The creator owns a pin throughout installation; publication does not
        // grant another owner permission to destroy this account.
        charge.commit();
        candidate->charge = static_cast<task_resource::Ticket&&>(charge);
    }
    return result;
}

void deny(ResourceCounters& counters) {
    if (counters.denied != UINT64_MAX)
        ++counters.denied;
}

void add(ResourceCounters& counters, size_t bytes) {
    ++counters.tasks;
    counters.bytes += bytes;
    if (counters.tasks > counters.peak_tasks)
        counters.peak_tasks = counters.tasks;
    if (counters.bytes > counters.peak_bytes)
        counters.peak_bytes = counters.bytes;
}

tunix_rlimit* select(ResourceLimits& limits, uint64_t resource) {
    switch (resource) {
    case TU_RLIMIT_CPU:
        return &limits.cpu;
    case TU_RLIMIT_FSIZE:
        return &limits.fsize;
    case TU_RLIMIT_STACK:
        return &limits.stack;
    case TU_RLIMIT_NPROC:
        return &limits.nproc;
    case TU_RLIMIT_NOFILE:
        return &limits.nofile;
    case TU_RLIMIT_MEMLOCK:
        return &limits.memlock;
    case TU_RLIMIT_THREADS:
        return &limits.threads;
    case TU_RLIMIT_TASK_BYTES:
        return &limits.bytes;
    case TU_RLIMIT_UID_TASK_BYTES:
        return &limits.uid_bytes;
    case TU_RLIMIT_NICE:
        return &limits.nice;
    case TU_RLIMIT_SIGPENDING:
        return &limits.sigpending;
    case TU_RLIMIT_MSGQUEUE:
        return &limits.msgqueue;
    default:
        return nullptr;
    }
}
}

uint64_t main_stack_limit(const Space& space) {
    auto* task = current_task();
    if (!task || task->process->space != &space)
        return 0; // Unpublished/foreign spaces never borrow the caller's limit.
    LockedIrq guard(task->process->authority_lock);
    return task->process->resource_limits.stack.current;
}

bool reserve_user_process(Process& process) {
    auto* account = get_account(process.credentials.user.real);
    if (!account)
        return false;
    process.resource_owner = account;
    LockedIrq guard(account->lock);
    ++account->usage.processes;
    return true;
}

void release_user_process(UserAccount* account) {
    if (!account)
        return;
    {
        LockedIrq guard(account->lock);
        if (!account->usage.processes)
            debug::panic("resource", "process accounting underflow");
        --account->usage.processes;
    }
    put_account(account);
}

task_resource::Error reserve_user_task(Process& process, ResourceCharge& charge, size_t bytes) {
    if (charge.process_ || !bytes)
        return task_resource::Error::invalid;
    for (;;) {
        const auto uid = credentials(process).user.real;
        auto* account = get_account(uid);
        if (!account)
            return task_resource::Error::memory;
        bool retry = false, admitted = false;
        {
            // Credential/limit updates serialize admission, followed by one UID
            // account lock. Allocation, index locking and final puts are outside.
            LockedIrq process_guard(process.authority_lock);
            if (process.credentials.user.real != uid) {
                retry = true;
            } else {
                LockedIrq uid_guard(account->lock);
                auto& p = process.resource_usage;
                auto& u = account->usage;
                const auto& limits = process.resource_limits;
                if (p.tasks >= limits.threads.current || u.tasks >= limits.nproc.current ||
                    p.bytes > limits.bytes.current || bytes > limits.bytes.current - p.bytes ||
                    u.bytes > limits.uid_bytes.current ||
                    bytes > limits.uid_bytes.current - u.bytes) {
                    deny(p);
                    deny(u);
                } else {
                    add(p, bytes);
                    add(u, bytes);
                    admitted = true;
                }
            }
        }
        if (admitted) {
            charge.process_ = &process;
            charge.account_ = account;
            charge.bytes_ = bytes;
            return task_resource::Error::none;
        }
        put_account(account);
        if (!retry)
            return task_resource::Error::limit;
    }
}

ResourceCharge& ResourceCharge::operator=(ResourceCharge&& other) noexcept {
    if (process_ || this == &other)
        __builtin_trap();
    process_ = other.process_;
    account_ = other.account_;
    bytes_ = other.bytes_;
    other.process_ = nullptr;
    return *this;
}

bool ResourceCharge::resize_backing(task_resource::Ticket& ticket, size_t bytes,
                                    task_resource::Kind kind) {
    LockedIrq process_guard(process_->authority_lock);
    LockedIrq uid_guard(account_->lock);
    auto& p = process_->resource_usage;
    auto& u = account_->usage;
    const auto old = ticket.bytes();
    if (bytes > old) {
        const size_t delta = bytes - old;
        const auto& limits = process_->resource_limits;
        if (p.bytes > limits.bytes.current || delta > limits.bytes.current - p.bytes ||
            u.bytes > limits.uid_bytes.current || delta > limits.uid_bytes.current - u.bytes) {
            deny(p);
            deny(u);
            return false;
        }
    }
    if (!bytes) {
        task_resource::Ticket released(static_cast<task_resource::Ticket&&>(ticket));
    } else if (old) {
        if (!ticket.resize_user_backing(bytes))
            return false;
    } else {
        if (task_resource::reserve(ticket, kind, task_resource::Origin::user, bytes) !=
            task_resource::Error::none)
            return false;
        ticket.commit();
    }
    p.bytes = p.bytes - old + bytes;
    u.bytes = u.bytes - old + bytes;
    bytes_ = bytes_ - old + bytes;
    if (p.bytes > p.peak_bytes)
        p.peak_bytes = p.bytes;
    if (u.bytes > u.peak_bytes)
        u.peak_bytes = u.bytes;
    return true;
}

ResourceCharge::~ResourceCharge() {
    if (!process_)
        return;
    {
        LockedIrq process_guard(process_->authority_lock);
        LockedIrq uid_guard(account_->lock);
        auto& p = process_->resource_usage;
        auto& u = account_->usage;
        if (!p.tasks || !u.tasks || p.bytes < bytes_ || u.bytes < bytes_)
            debug::panic("resource", "task accounting underflow");
        --p.tasks;
        --u.tasks;
        p.bytes -= bytes_;
        u.bytes -= bytes_;
    }
    put_account(account_);
}

UserAccount* admit_signal(Process& receiver) {
    uint32_t uid;
    uint64_t limit;
    {
        LockedIrq guard(receiver.authority_lock);
        uid = receiver.credentials.user.real;
        limit = receiver.resource_limits.sigpending.current;
    }
    auto* account = get_account(uid);
    if (!account)
        return nullptr;
    {
        LockedIrq guard(account->lock);
        if (account->queued_signals < limit) {
            ++account->queued_signals;
            return account;
        }
    }
    put_account(account);
    return nullptr;
}

void release_signal(UserAccount* account) {
    {
        LockedIrq guard(account->lock);
        --account->queued_signals;
    }
    put_account(account);
}

long reserve_inotify(uint32_t uid, UserAccount*& owner) {
    auto* account = get_account(uid);
    if (!account)
        return -TU_ENOMEM;
    {
        LockedIrq lock(account->lock);
        if (account->inotify_instances < tuning::get(tuning::inotify_max_instances)) {
            ++account->inotify_instances;
            owner = account;
            tuning::notification_metric(tuning::inotify_instances);
            return 0;
        }
    }
    put_account(account);
    return -TU_EMFILE;
}

void release_inotify(UserAccount& account) {
    {
        LockedIrq lock(account.lock);
        if (!account.inotify_instances--)
            debug::panic("inotify", "instance charge underflow");
    }
    tuning::notification_metric(tuning::inotify_instances, -1);
    put_account(&account);
}

bool reserve_watch(UserAccount& account) {
    LockedIrq lock(account.lock);
    if (account.inotify_watches >= tuning::get(tuning::inotify_max_watches))
        return false;
    ++account.inotify_watches;
    tuning::notification_metric(tuning::inotify_watches);
    return true;
}

void release_watch(UserAccount& account) {
    LockedIrq lock(account.lock);
    if (!account.inotify_watches--)
        debug::panic("inotify", "watch charge underflow");
    tuning::notification_metric(tuning::inotify_watches, -1);
}

long reserve_message_queue(Process& process, size_t bytes, UserAccount*& reservation) {
    for (;;) {
        auto uid = credentials(process).user.real;
        auto* account = get_account(uid);
        if (!account)
            return -TU_ENOMEM;
        bool retry;
        {
            LockedIrq process_guard(process.authority_lock);
            retry = process.credentials.user.real != uid;
            if (!retry) {
                LockedIrq account_guard(account->lock);
                const auto limit = process.resource_limits.msgqueue.current;
                if (account->message_queue_bytes <= limit &&
                    bytes <= limit - account->message_queue_bytes) {
                    account->message_queue_bytes += bytes;
                    reservation = account;
                    return 0;
                }
            }
        }
        put_account(account);
        if (!retry)
            return -TU_EMFILE;
    }
}

void release_message_queue(UserAccount& account, size_t bytes) {
    {
        LockedIrq guard(account.lock);
        if (bytes > account.message_queue_bytes)
            debug::panic("resource", "message queue charge underflow");
        account.message_queue_bytes -= bytes;
    }
    put_account(&account);
}

long reserve_pipe_pages(uint32_t uid, bool privileged, unsigned& pages, UserAccount*& owner) {
    auto* account = get_account(uid);
    if (!account)
        return -TU_ENOMEM;
    {
        LockedIrq guard(account->lock);
        const auto max = tuning::get(tuning::pipe_max_size) / memory::page_size;
        if (!privileged && pages > max)
            pages = max;
        const auto soft = tuning::get(tuning::pipe_user_pages_soft);
        if (!privileged && soft && account->pipe_pages + pages > soft)
            pages = 2; // Linux PIPE_MIN_DEF_BUFFERS.
        const auto hard = tuning::get(tuning::pipe_user_pages_hard);
        if (privileged || !hard || account->pipe_pages + pages <= hard) {
            account->pipe_pages += pages;
            owner = account;
            return 0;
        }
    }
    put_account(account);
    return -TU_ENFILE;
}

bool resize_pipe_pages(UserAccount& account, unsigned old_pages, unsigned new_pages,
                       bool privileged) {
    LockedIrq guard(account.lock);
    if (old_pages > account.pipe_pages)
        debug::panic("pipe", "page reservation underflow");
    const auto total = account.pipe_pages - old_pages + new_pages;
    if (!privileged && new_pages > old_pages) {
        const auto soft = tuning::get(tuning::pipe_user_pages_soft);
        const auto hard = tuning::get(tuning::pipe_user_pages_hard);
        if ((soft && total > soft) || (hard && total > hard))
            return false;
    }
    account.pipe_pages = total;
    return true;
}

void release_pipe_pages(UserAccount& account, unsigned pages) {
    (void)resize_pipe_pages(account, pages, 0, true);
    put_account(&account);
}

unsigned descriptor_limit(const vfs::Files& files) {
    auto* task = current_task();
    if (!task || task->process->files != &files)
        return TU_OPEN_MAX;
    return unsigned(
        __atomic_load_n(&task->process->resource_limits.nofile.current, __ATOMIC_ACQUIRE));
}

uint64_t file_size_limit(const Process& process) {
    return __atomic_load_n(&process.resource_limits.fsize.current, __ATOMIC_ACQUIRE);
}

long resource_syscall(int operation, uint64_t resource, uintptr_t address, uintptr_t previous) {
    auto& p = *current_task()->process;
    if (operation == TU_TASK_USAGE) {
        if (resource != sizeof(tunix_task_usage))
            return -TU_EINVAL;
        tunix_task_usage result{};
        result.version = 1;
        result.bytes = sizeof(result);
        const auto global = task_resource::statistics();
        result.threads_reserved = global.threads.reserved;
        result.threads_live = global.threads.live;
        result.threads_retiring = global.threads.retiring;
        result.owners = global.processes.count();
        result.charged_bytes = global.bytes;
        result.peak_charged_bytes = global.peak_bytes;
        result.metadata_bytes = global.metadata.bytes;
        result.user_shadow_bytes = global.backing.bytes;
        result.denied = global.denied;
        {
            LockedIrq guard(p.authority_lock);
            result.real_uid = p.credentials.user.real;
            result.process_tasks = p.resource_usage.tasks;
            result.process_bytes = p.resource_usage.bytes;
            result.process_peak_tasks = p.resource_usage.peak_tasks;
            result.process_peak_bytes = p.resource_usage.peak_bytes;
            result.process_denied = p.resource_usage.denied;
        }
        if (auto* account = find_account(result.real_uid)) {
            {
                LockedIrq guard(account->lock);
                result.uid_tasks = account->usage.tasks;
                result.uid_bytes = account->usage.bytes;
                result.uid_processes = account->usage.processes;
                result.uid_peak_tasks = account->usage.peak_tasks;
                result.uid_peak_bytes = account->usage.peak_bytes;
                result.uid_denied = account->usage.denied;
            }
            put_account(account);
        }
        const auto managed = memory::managed_usage();
        result.managed_reserved_pages = managed.reserved_pages;
        result.managed_backing_pages = managed.backing_pages;
        result.managed_metadata_pages = managed.metadata_pages;
        result.cached_frame_pages = memory::cached_frames();
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
        result.shadow_split_pages = memory::shadow_backing_table_pages();
#endif
        cleanup_usage(result.cleanup_queued, result.cleanup_waiting);
        result.physical_free_pages = memory::pages.free_pages();
#if TUNIX_PERF_TESTS
        result.diagnostic = 1;
        for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
            thread::SchedulerStatistics stats;
            if (!thread::scheduler_statistics(cpu, stats))
                return -TU_EIO;
            result.queue_acquisitions += stats.queue.acquisitions;
            result.queue_wait_ns += stats.queue.acquire_ns;
            result.queue_hold_ns += stats.queue.hold_ns;
            if (stats.queue.hold_max_ns > result.queue_hold_max_ns)
                result.queue_hold_max_ns = stats.queue.hold_max_ns;
            for (unsigned bucket = 0; bucket < 32; ++bucket)
                result.queue_hold_histogram[bucket] += stats.queue.hold_histogram[bucket];
            result.timer_interrupts += stats.timer_interrupts;
            if (stats.timer_handler_max_ns > result.timer_handler_max_ns)
                result.timer_handler_max_ns = stats.timer_handler_max_ns;
            result.remote_ipis += stats.remote_ipis;
        }
#endif
        return copy_to(*p.space, address, &result, sizeof(result)) ? 0 : -TU_EFAULT;
    }
    tunix_rlimit value;
    if (operation == TU_SETRLIMIT && !copy_from(*p.space, &value, address, sizeof(value)))
        return -TU_EFAULT;
    tunix_rlimit original;
    if (operation == TU_SETRLIMIT && resource == TU_RLIMIT_CPU) {
        if (auto error = set_cpu_limit(p, value, false, previous ? &original : nullptr))
            return error;
    } else {
        LockedIrq guard(p.authority_lock);
        auto* limit = select(p.resource_limits, resource);
        if (!limit)
            return -TU_EINVAL;
        if (operation == TU_GETRLIMIT) {
            value = *limit;
        } else if (operation == TU_SETRLIMIT) {
            if (previous)
                original = *limit;
            if (value.current > value.maximum)
                return -TU_EINVAL;
            if (value.maximum > limit->maximum &&
                (p.credentials.user.effective != 0 || confinement::active(p)))
                return -TU_EPERM;
            if (resource == TU_RLIMIT_NOFILE || resource == TU_RLIMIT_MEMLOCK ||
                resource == TU_RLIMIT_FSIZE) {
                if (resource == TU_RLIMIT_NOFILE &&
                    value.maximum > tuning::get(tuning::descriptor_ceiling))
                    return -TU_EPERM;
                limit->maximum = value.maximum;
                __atomic_store_n(&limit->current, value.current, __ATOMIC_RELEASE);
            } else
                *limit = value;
        } else {
            return -TU_ENOSYS;
        }
    }
    // A prlimit64 write commits even when the subsequent old-limit copy
    // faults. Caller memory must never be touched under the authority lock.
    if (operation == TU_SETRLIMIT)
        return !previous || copy_to(*p.space, previous, &original, sizeof(original)) ? 0
                                                                                     : -TU_EFAULT;
    return copy_to(*p.space, address, &value, sizeof(value)) ? 0 : -TU_EFAULT;
}

uint64_t memory_lock_limit(const Space& space) {
    auto* task = current_task();
    if (!task || task->process->space != &space)
        return 0;
    return __atomic_load_n(&task->process->resource_limits.memlock.current, __ATOMIC_ACQUIRE);
}
}

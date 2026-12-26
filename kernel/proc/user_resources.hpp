// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/task_resources.hpp>
#include <kernel/ipc_queue_limits.hpp>
#include <tunix/resource.h>

namespace kernel::user {
struct Process;
struct UserAccount;
struct CpuTimerClock;

struct ResourceCounters {
    uint64_t tasks = 0, bytes = 0, processes = 0;
    uint64_t peak_tasks = 0, peak_bytes = 0, denied = 0;
};

struct ResourceLimits {
    static constexpr uint64_t default_stack = 8 * 1024 * 1024;
    tunix_rlimit cpu{UINT64_MAX, UINT64_MAX}; ///< Process execution seconds.
    tunix_rlimit fsize{UINT64_MAX, UINT64_MAX};
    tunix_rlimit stack{default_stack, UINT64_MAX}; ///< Main VMA growth; inherited across fork/exec.
    tunix_rlimit nproc{UINT64_MAX, UINT64_MAX};
    tunix_rlimit threads{UINT64_MAX, UINT64_MAX};
    tunix_rlimit bytes{UINT64_MAX, UINT64_MAX};
    tunix_rlimit uid_bytes{UINT64_MAX, UINT64_MAX};
    tunix_rlimit nice{0, 0}; ///< Matching Linux RLIMIT_NICE encoding, inherited across fork/exec.
    tunix_rlimit sigpending{UINT64_MAX, UINT64_MAX};
    tunix_rlimit msgqueue{ipc::queue_limits::uid_bytes, ipc::queue_limits::uid_bytes};
    // Linux boot-time INR_OPEN_CUR/INR_OPEN_MAX. The sparse table grows on use.
    tunix_rlimit nofile{TU_OPEN_MAX, 4096};
    tunix_rlimit memlock{8 * 1024 * 1024, 8 * 1024 * 1024}; ///< Locked virtual pages in bytes.
};

class ResourceCharge {
public:
    ResourceCharge() = default;
    ~ResourceCharge();
    /// Adjust storage under the original admission UID and current ceilings.
    /// Metadata tickets can be acquired or released as a whole.
    bool resize_backing(task_resource::Ticket& ticket, size_t bytes,
                        task_resource::Kind kind = task_resource::Kind::backing);
    ResourceCharge(const ResourceCharge&) = delete;
    ResourceCharge& operator=(const ResourceCharge&) = delete;

    ResourceCharge(ResourceCharge&& other) noexcept {
        *this = static_cast<ResourceCharge&&>(other);
    }

    ResourceCharge& operator=(ResourceCharge&& other) noexcept;

private:
    friend task_resource::Error reserve_user_task(Process&, ResourceCharge&, size_t);
    Process* process_ = nullptr;
    UserAccount* account_ = nullptr;
    size_t bytes_ = 0;
};

task_resource::Error reserve_user_task(Process&, ResourceCharge&, size_t bytes);
bool reserve_user_process(Process&);
void release_user_process(UserAccount*);
/// The optional old value of a replacement limit is sampled under the
/// same owner lock. User copies run before and after the transaction.
long resource_syscall(int operation, uint64_t resource, uintptr_t address, uintptr_t previous = 0);
long set_cpu_limit(Process&, tunix_rlimit, bool inherited = false, tunix_rlimit* old = nullptr);
void retire_cpu_limit(Process&);
uint64_t file_size_limit(const Process&);
UserAccount* admit_signal(Process& receiver);
void release_signal(UserAccount*);
/// A live instance retains the creator's UID ledger across fork, exec and credential changes.
long reserve_inotify(uint32_t uid, UserAccount*& owner);
void release_inotify(UserAccount&);
bool reserve_watch(UserAccount&);
void release_watch(UserAccount&);
long reserve_message_queue(Process&, size_t bytes, UserAccount*&);
void release_message_queue(UserAccount&, size_t bytes);
long reserve_pipe_pages(uint32_t uid, bool privileged, unsigned& pages, UserAccount*&);
bool resize_pipe_pages(UserAccount&, unsigned old_pages, unsigned new_pages, bool privileged);
void release_pipe_pages(UserAccount&, unsigned pages);
void cleanup_usage(uint64_t& queued, uint64_t& waiting);
}

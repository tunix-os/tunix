// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <kernel/execution_account.hpp>
#include <stddef.h>
#include <kernel/task_resources.hpp>
#include <kernel/posix_timer.hpp>
#if TUNIX_SCHED_WORKLOAD_GROUPS
#include <kernel/workload_path.hpp>
#endif

namespace kernel::thread {
struct Thread;
}

namespace kernel::process {
struct Process;

struct Id {
    uint64_t value;
};

// An address-space identity, deliberately distinct from a process identity.
// Kernel groups share one root; user processes supply a private root whose
// supervisor half borrows permanent kernel ancestors.
struct AddressSpace {
    enum class Kind { kernel, user };
    Kind kind;
    uint64_t root = 0;
};

Process& kernel_process();
void initialize_kernel_space(uint64_t root); // Bootstrap, before publishing any threads.

// Kernel groups provide identity and thread lifetime without address-space
// isolation. The returned reference remains the caller's responsibility.
Process* create_kernel(
    const char* name, task_resource::Error* error = nullptr,
    task_resource::Origin origin = task_resource::Origin::kernel); // Any CPU, process/boot context.
#if TUNIX_SELF_TESTS
bool allocation_self_test();
#endif
Id id(const Process& process);
#if TUNIX_SCHED_WORKLOAD_GROUPS
/// The caller serializes publication and masks local interrupts.
void set_workload_path(Process&, const sched::WorkloadPath&);
sched::WorkloadPath workload_path(const Process&);
#endif
task_resource::Origin origin(const Process& process);
const char* name(const Process& process); // Valid while holding a reference.
const AddressSpace& address_space(const Process& process);
size_t thread_count(Process& process);
// Creation returns an owning reference. Retain/release manage additional
// references; destroy consumes the sole owning reference, only with no threads.
// A reference must already be owned when retaining, never revive a raw pointer.
void retain(Process& process);
void release(Process& process);
bool destroy(Process& process); // Success invalidates the pointer; false while referenced/nonempty.
void set_address_space(Process& process, const AddressSpace& space);
/// Representative CPU of the preferred LLC, or UINT32_MAX without a sample.
unsigned preferred_cache_cpu(const Process& process);
// IF clear, ordinary maskable execution only. No NMI/MC publication.
/// Allocate secondary CPU shards before the first AP enters the scheduler.
bool prepare_ap_accounting(size_t aps);
void initialize_accounting(unsigned cpu, uint64_t now);
void execution_begin(Process&, unsigned cpu, uint64_t now, account::Timeline& thread);
account::Mode execution_mode(account::Mode);
bool cpu_times(unsigned cpu, uint64_t now, account::Times&);
bool execution_times(const Process&, uint64_t now, account::Times&);
// Authoritative sampling for accounting calls. Caller owns a process reference
// and holds no locks/preemption exclusion; contended shards use an owning-CPU
// RPC. Unlike observational reads, publication contention does not omit data.
bool usage_times(const Process&, account::Usage&);
user::CpuTimerWatch& cpu_timer_watch(Process&);
bool executing_here(const Process&);
/// Nonblocking CPU-clock sample for a deferred deadline check.
bool cpu_timer_sample(const Process&, uint64_t now, uint64_t& used);
#if TUNIX_SELF_TESTS
bool usage_sampling_self_test(const Process&);
#endif
void execution_end(Process&, unsigned cpu, uint64_t now);
bool cpu_execution_time(unsigned cpu, uint64_t now, uint64_t& total);
bool execution_time(const Process&, uint64_t now, uint64_t& total);
void observe_execution(Process& process, unsigned cpu, uint64_t now, uint64_t elapsed);
}

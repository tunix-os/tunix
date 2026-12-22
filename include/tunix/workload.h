// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#ifndef TUNIX_WORKLOAD_H
#define TUNIX_WORKLOAD_H

#include <stdint.h>

#define TUNIX_WORKLOAD_VERSION 1
/* Native syscall number for the workload observation interface. */
enum { TU_WORKLOAD = 589 };

enum tunix_workload_operation {
    TU_WORKLOAD_SAMPLE = 1,
    TU_WORKLOAD_ENTER_APP = 2,
    TU_WORKLOAD_ENTER_LIMITED = 3,
    TU_WORKLOAD_RESOURCES = 4,
};

enum tunix_workload_kind {
    TU_WORKLOAD_SYSTEM = 1,
    TU_WORKLOAD_USER,
    TU_WORKLOAD_LOGIN,
    TU_WORKLOAD_SERVICE,
    TU_WORKLOAD_JOB,
    TU_WORKLOAD_APP,
};

/** Observe direct members of the selected process's workload. Start with only
 * version, size and pid (0 means self). Follow `after` while `more` is set,
 * retaining process, identity and revision. Sum the page's CPU times; the
 * first page includes service already charged by departed members.
 * A change to membership during a scan returns EAGAIN. ESRCH or ESTALE
 * invalidates the selector. Times exclude IRQs and include on-CPU writers. */
struct tunix_workload_sample {
    uint32_t version, size;
    int32_t pid;
    uint32_t more;
    uint64_t process, identity, revision, after;
    uint64_t parent, user_ns, kernel_ns, members;
    uint32_t kind, uid, service_role, reserved;
};

/** Optional application and worker-job controls. Initialize version and size, zero the
 * remaining fields for normal desktop defaults. Relative weights use 1..10000
 * with 100 as normal. Only machine administrators can raise them above normal
 * or request protected memory. Zero byte and task ceilings inherit the enclosing limits.
 * CPU time is shared across threads and processors. A quota of 50,000 us
 * in a 100,000 us period permits half of one CPU. */
struct tunix_workload_limits {
    uint32_t version, size;
    uint32_t cpu_weight, io_weight;
    uint64_t cpu_quota_us, cpu_period_us;
    uint64_t memory_low, memory_high, memory_max;
    uint64_t tasks_max, ipc_max;
};

/** Subtree snapshot of the target's immediate account. Supply version, size and pid (zero selects self).
 * Optional process incarnation and account identity prevent selector reuse.
 * Individual counters are sampled independently and include reservations.
 * Unconfigured workloads return ENOENT. All memory and I/O counts are bytes. */
struct tunix_workload_resources {
    uint32_t version, size;
    int32_t pid;
    uint32_t reserved;
    uint64_t process, identity;
    struct tunix_workload_limits limits;
    uint64_t tasks, tasks_denied;
    uint64_t cpu_ns, throttled_ns, throttles;
    uint64_t memory, peak, compressed, wired, cached, high_events, memory_denied;
    uint64_t ipc, ipc_denied, io_read, io_written;
};

struct tunix_worker;

/** The two inputs are copied while the calling process owns launch authority. */
struct tunix_limited_worker {
    const struct tunix_worker* worker;
    const struct tunix_workload_limits* limits;
};

#ifdef __cplusplus
static_assert(sizeof(tunix_workload_limits) == 72);
static_assert(sizeof(struct tunix_workload_sample) == 96);
extern "C" {
#endif

int tunix_workload_sample(struct tunix_workload_sample*);
/** Start an application workload for the calling, single-threaded process. */
int tunix_workload_enter_app(void);
/** Start an application with immutable resource policy inherited by all
 * descendants. Existing pages keep their original owner until replacement. */
int tunix_workload_enter_limited(const struct tunix_workload_limits*);
int tunix_workload_resources(struct tunix_workload_resources*);
/** Admit an isolated worker's budget before loading its ELF. An unconfined
 * launcher starts an application. An application can allocate a worker job
 * with additional ceilings. Job I/O weight is inherited (zero or unchanged).
 * A nested job request fails with EPERM. Use tunix_worker_spawn for ordinary
 * inheritance at either level. @see [Resource controls](workload-resources.md) */
int tunix_worker_spawn_limited(const struct tunix_worker*, const struct tunix_workload_limits*);

#ifdef __cplusplus
}
#endif
#endif

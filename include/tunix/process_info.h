// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

#define TU_PROCESS_INFO_VERSION 1
#define TU_PROCESS_INFO_BATCH 16
#define TU_PROCESS_INFO_NAME 64

// Validity is explicit: backing bytes are NOT RSS; scheduled time is NOT a
// POSIX user/system split. Units and identities do not depend on host tick rate.
enum { TU_PROCESS_TIME_VALID = 1, TU_PROCESS_MEMORY_VALID = 2, TU_PROCESS_NAME_VALID = 4 };

enum { TU_PROCESS_LIVE = 1, TU_PROCESS_STOPPED = 2, TU_PROCESS_EXITING = 3, TU_PROCESS_ZOMBIE = 4 };

struct tunix_process_info {
    uint64_t incarnation, image_epoch, started_ns, sampled_ns;
    uint64_t scheduled_ns, virtual_bytes, backing_bytes;
    int32_t pid, ppid, pgid, sid;
    uint32_t ruid, euid, rgid, egid, state, threads, valid, has_terminal;
    char name[TU_PROCESS_INFO_NAME];
};

// Initialize version/bytes, zero after/limit/reserved. pid=0 enumerates, or
// pid>0 selects one PID. Returned after/limit continue the bounded traversal.
// A batch is observational, not an atomic system-wide snapshot. count=0 ends it.
struct tunix_process_query {
    uint32_t version, bytes;
    uint64_t after, limit;
    int32_t pid;
    uint32_t count;
    uint64_t reserved[2];
    struct tunix_process_info records[TU_PROCESS_INFO_BATCH];
};

#define TU_SYSTEM_INFO_CPUS 64

struct tunix_cpu_info {
    uint64_t scheduled_ns;
    uint32_t cpu, valid;
};

struct tunix_system_info {
    uint32_t version, bytes;
    uint64_t sampled_ns, free_pages, cached_pages;
    uint32_t online_cpus, page_bytes;
    struct tunix_cpu_info cpus[TU_SYSTEM_INFO_CPUS];
};

// V2 extends measurements without changing v1 record strides or callers.
#define TU_PROCESS_INFO_VERSION_2 2

enum { TU_PROCESS_CPU_VALID = 8, TU_PROCESS_RSS_VALID = 16 };

enum { TU_CPU_SCHEDULED_VALID = 1, TU_CPU_MODES_VALID = 2 };

struct tunix_process_info_v2 {
    struct tunix_process_info base;
    uint64_t user_ns, kernel_ns, irq_ns, resident_bytes;
};

struct tunix_process_query_v2 {
    uint32_t version, bytes;
    uint64_t after, limit;
    int32_t pid;
    uint32_t count;
    uint64_t reserved[2];
    struct tunix_process_info_v2 records[TU_PROCESS_INFO_BATCH];
};

struct tunix_cpu_times {
    uint64_t user_ns, kernel_ns, irq_ns, idle_ns;
};

struct tunix_system_info_v2 {
    // Initialize base.version=2 and base.bytes=sizeof(the entire v2 structure).
    struct tunix_system_info base;
    struct tunix_cpu_times times[TU_SYSTEM_INFO_CPUS];
};

/** System query v3 adds a page-accounting sample to the v2 CPU data.
 * base.cached_pages remains the allocator's free per-CPU reserve.
 * file_cache_pages counts physical file and block cache backing once.
 * available_pages estimates capacity from free pages, the free reserve and
 * cache backing. Cache reclaim can require writeback or outstanding pins
 * to retire. The counters are sampled independently.
 */
struct tunix_system_info_v3 {
    struct tunix_system_info_v2 v2;
    uint64_t managed_pages, file_cache_pages, available_pages;
};

/** One v4 CPU row. Validity bits describe independently sampled counters. */
struct tunix_cpu_sample {
    struct tunix_cpu_info info;
    struct tunix_cpu_times times;
};

/** Set version=4, bytes=sizeof(query). A zero capacity reads the summary only.
 * Otherwise rows points to capacity writable samples starting at first_cpu.
 * count receives the number written. first_cpu at or past online_cpus yields zero.
 */
struct tunix_system_info_v4 {
    uint32_t version, bytes;
    uint32_t first_cpu, capacity;
    uint64_t rows;
    uint32_t count, online_cpus, page_bytes, reserved;
    uint64_t sampled_ns, free_pages, cached_pages;
    uint64_t managed_pages, file_cache_pages, available_pages;
};

// V3 carries bounded observation metadata; v1/v2 layouts remain unchanged.
#define TU_PROCESS_INFO_VERSION_3 3
#define TU_PROCESS_INFO_ARGS 512
#define TU_PROCESS_INFO_TTY 32

enum {
    TU_PROCESS_ARGS_VALID = 32,
    TU_PROCESS_ARGS_TRUNCATED = 64,
    TU_PROCESS_RUN_STATE_VALID = 128,
    TU_PROCESS_START_VALID = 256,
    TU_PROCESS_NICE_VALID = 512
};

enum { TU_PROCESS_RUNNABLE = 1, TU_PROCESS_SLEEPING = 2 };

struct tunix_process_info_v3 {
    struct tunix_process_info_v2 base;
    uint64_t terminal_id;         // Stable device identity, zero means no controlling tty.
    uint64_t started_realtime_ns; // UTC at creation, only when START_VALID is set.
    uint32_t run_state;
    int32_t nice;                       // Current userspace policy starts at POSIX neutral zero.
    char terminal[TU_PROCESS_INFO_TTY]; // Device basename, not a kernel address.
    char args[TU_PROCESS_INFO_ARGS];    // Exec-time argv only, space joined, NUL terminated.
};

struct tunix_process_query_v3 {
    uint32_t version, bytes;
    uint64_t after, limit;
    int32_t pid;
    uint32_t count;
    uint64_t reserved[2];
    struct tunix_process_info_v3 records[TU_PROCESS_INFO_BATCH];
};
/** V4 adds logical nonresident owned aliases. This is not unique physical
 * compressed storage: fork/shared aliases can count the same page, and a peer
 * may already have restored its backing. Pool sysctls report actual RAM. */
#define TU_PROCESS_INFO_VERSION_4 4
enum { TU_PROCESS_PAGED_VALID = 1024 };
struct tunix_process_info_v4 {
    struct tunix_process_info_v3 base;
    uint64_t paged_bytes;
};
struct tunix_process_query_v4 {
    uint32_t version, bytes;
    uint64_t after, limit;
    int32_t pid;
    uint32_t count;
    uint64_t reserved[2];
    struct tunix_process_info_v4 records[TU_PROCESS_INFO_BATCH];
};

#ifdef __cplusplus
extern "C" {
#endif
int tunix_process_query(struct tunix_process_query*);
int tunix_system_query(struct tunix_system_info*);
int tunix_process_query_v2(struct tunix_process_query_v2*);
int tunix_process_query_v3(struct tunix_process_query_v3*);
int tunix_process_query_v4(struct tunix_process_query_v4*);
int tunix_system_query_v2(struct tunix_system_info_v2*);
int tunix_system_query_v3(struct tunix_system_info_v3*);
int tunix_system_query_v4(struct tunix_system_info_v4*);
#ifdef __cplusplus
}
#endif

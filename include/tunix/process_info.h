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
#ifdef __cplusplus
extern "C" {
#endif
int tunix_process_query(struct tunix_process_query*);
int tunix_system_query(struct tunix_system_info*);
int tunix_process_query_v2(struct tunix_process_query_v2*);
int tunix_system_query_v2(struct tunix_system_info_v2*);
#ifdef __cplusplus
}
#endif

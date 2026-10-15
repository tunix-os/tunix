#pragma once
#include <tunix.h>

/* Diagnostics for quiescent test/benchmark phases. Selection never enables an
 * unqualified instruction. Counters are thread-local and omitted in production. */
enum { TUNIX_SYNC_AUTO, TUNIX_SYNC_PARK, TUNIX_SYNC_PAUSE, TUNIX_SYNC_MWAITX, TUNIX_SYNC_WAITPKG };

struct tunix_runtime_stats {
    uint64_t mapped_bytes, peak_mapped_bytes, live_threads, peak_live_threads;
};

struct tunix_sync_stats {
    uint64_t waits, wakes, hardware_attempts, pauses;
};
#ifdef __cplusplus
extern "C" {
#endif
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
int tunix_sync_set_wait(int);
void tunix_sync_get_stats(struct tunix_sync_stats*, int reset);
uint64_t tunix_sync_usable_waits(void);
void tunix_thread_runtime_stats(struct tunix_runtime_stats*);
#endif
#ifdef __cplusplus
}
#endif

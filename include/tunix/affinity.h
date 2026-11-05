#pragma once
#include <stdint.h>
#include <tunix/cpu_clock.h>

/** Native v1 affinity operations. No cross-process scheduling authority. */
enum { TU_AFFINITY_GET = 0, TU_AFFINITY_SET = 1 };

/** Fixed native mask supports CPUs 0..63; unavailable bits are rejected.
 * An all-zero target selects the caller. Explicit targets require complete
 * process/task generations; numeric IDs alone cannot retarget a recycled task.
 * The identity structure carries identity only, never clock-read authority.
 * GET returns the current mask and process ceiling. SET reads mask and requires
 * allowed=0; it has no copyout and cannot report EFAULT after changing placement.
 * See docs/thread-affinity.md for lifetime, inheritance and future taskset policy.
 */
struct tunix_thread_affinity {
    struct tunix_clock_target target;
    uint64_t mask;    /**< Requested/current eligible CPUs; a nonempty subset. */
    uint64_t allowed; /**< GET: immutable process ceiling. SET: must be zero. */
};

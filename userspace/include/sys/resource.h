#pragma once
#include <tunix.h>
#include <tunix/resource.h>
#include <sys/time.h>

#define RUSAGE_SELF 0
#define RUSAGE_CHILDREN (-1)

// POSIX requires these two fields; BSD/Linux extra statistics are not invented.
struct rusage {
    struct timeval ru_utime, ru_stime;
};

typedef uint64_t rlim_t;
#define RLIM_INFINITY TU_RLIM_INFINITY
#define RLIMIT_CPU TU_RLIMIT_CPU
#define RLIMIT_FSIZE TU_RLIMIT_FSIZE
#define RLIMIT_STACK TU_RLIMIT_STACK
#define RLIMIT_NPROC TU_RLIMIT_NPROC
#define RLIMIT_NOFILE TU_RLIMIT_NOFILE
#define RLIMIT_MEMLOCK TU_RLIMIT_MEMLOCK
#define RLIMIT_SIGPENDING TU_RLIMIT_SIGPENDING
#define RLIMIT_MSGQUEUE TU_RLIMIT_MSGQUEUE
#define RLIMIT_TUNIX_THREADS TU_RLIMIT_THREADS
#define RLIMIT_TUNIX_TASK_BYTES TU_RLIMIT_TASK_BYTES
#define RLIMIT_TUNIX_UID_TASK_BYTES TU_RLIMIT_UID_TASK_BYTES

/** Process-wide, inherited soft/hard limits. RLIM_INFINITY means unlimited.
 * RLIMIT_STACK bounds future main-stack VMA growth, not resident RAM. Libc
 * samples its startup soft value for pthread defaults; attributes override it.
 * @see [Stack policy](process-address-space.md#userspace-stack-policy)
 */
struct rlimit {
    rlim_t rlim_cur; ///< Enforced soft ceiling; lowering it does not unmap storage.
    rlim_t rlim_max; ///< Hard ceiling; raising it requires effective UID zero.
};
#ifdef __cplusplus
extern "C" {
#endif
int getrusage(int who, struct rusage* usage);
/// Read this process's selected limit; unknown resources fail with EINVAL.
int getrlimit(int resource, struct rlimit* limit);
/// Set soft/hard ceilings, requiring rlim_cur <= rlim_max; see stack policy above.
int setrlimit(int resource, const struct rlimit* limit);
int tunix_get_task_usage(struct tunix_task_usage* usage);
#ifdef __cplusplus
}
#endif

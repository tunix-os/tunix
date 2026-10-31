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
#define RLIMIT_NPROC TU_RLIMIT_NPROC
#define RLIMIT_TUNIX_THREADS TU_RLIMIT_THREADS
#define RLIMIT_TUNIX_TASK_BYTES TU_RLIMIT_TASK_BYTES
#define RLIMIT_TUNIX_UID_TASK_BYTES TU_RLIMIT_UID_TASK_BYTES

struct rlimit {
    rlim_t rlim_cur, rlim_max;
};
#ifdef __cplusplus
extern "C" {
#endif
int getrusage(int who, struct rusage* usage);
int getrlimit(int resource, struct rlimit* limit);
int setrlimit(int resource, const struct rlimit* limit);
int tunix_get_task_usage(struct tunix_task_usage* usage);
#ifdef __cplusplus
}
#endif

#pragma once
#include <tunix.h>
#include <tunix/resource.h>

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
int getrlimit(int resource, struct rlimit* limit);
int setrlimit(int resource, const struct rlimit* limit);
int tunix_get_task_usage(struct tunix_task_usage* usage);
#ifdef __cplusplus
}
#endif

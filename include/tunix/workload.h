#ifndef TUNIX_WORKLOAD_H
#define TUNIX_WORKLOAD_H

#include <stdint.h>

#define TUNIX_WORKLOAD_VERSION 1
/* Native syscall number for the workload observation interface. */
enum { TU_WORKLOAD = 589 };

enum tunix_workload_operation {
    TU_WORKLOAD_SAMPLE = 1,
    TU_WORKLOAD_ENTER_APP = 2,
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

#ifdef __cplusplus
static_assert(sizeof(struct tunix_workload_sample) == 96);
extern "C" {
#endif

int tunix_workload_sample(struct tunix_workload_sample*);
/** Start an application workload for the calling, single-threaded process. */
int tunix_workload_enter_app(void);

#ifdef __cplusplus
}
#endif
#endif

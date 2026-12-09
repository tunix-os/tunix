#include <tunix/workload.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace {
const char* name(unsigned kind) {
    switch (kind) {
    case TU_WORKLOAD_SYSTEM: return "system";
    case TU_WORKLOAD_USER: return "user";
    case TU_WORKLOAD_LOGIN: return "login";
    case TU_WORKLOAD_SERVICE: return "service";
    case TU_WORKLOAD_JOB: return "job";
    case TU_WORKLOAD_APP: return "application";
    default: return "unknown";
    }
}

int observe(int pid) {
    // A busy group can revise its membership during a paged read. A retry
    // starts from the new group without reusing partial CPU totals.
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        struct tunix_workload_sample row{};
        row.version = TUNIX_WORKLOAD_VERSION;
        row.size = sizeof(row);
        row.pid = pid;
        uint64_t user = 0, kernel = 0;
        for (;;) {
            if (tunix_workload_sample(&row))
                break;
            if (UINT64_MAX - user < row.user_ns || UINT64_MAX - kernel < row.kernel_ns) {
                errno = EOVERFLOW;
                break;
            }
            user += row.user_ns;
            kernel += row.kernel_ns;
            if (!row.more) {
                printf("id=%llu parent=%llu kind=%s uid=%u role=%u members=%llu user_ns=%llu kernel_ns=%llu\n",
                       (unsigned long long)row.identity, (unsigned long long)row.parent,
                       name(row.kind), row.uid, row.service_role, (unsigned long long)row.members,
                       (unsigned long long)user, (unsigned long long)kernel);
                return 0;
            }
        }
        if (errno != EAGAIN)
            break;
    }
    perror("workload show");
    return 1;
}
}

int workload_main(int argc, char** argv) {
    if (argc >= 3 && !strcmp(argv[1], "run")) {
        if (tunix_workload_enter_app()) {
            perror("workload run");
            return 1;
        }
        execvp(argv[2], argv + 2);
        const int status = errno == ENOENT ? 127 : 126;
        perror(argv[2]);
        return status;
    }
    if (argc == 2 && !strcmp(argv[1], "show"))
        return observe(0);
    if (argc == 3 && !strcmp(argv[1], "show")) {
        char* end;
        errno = 0;
        const long pid = strtol(argv[2], &end, 10);
        if (!errno && !*end && pid > 0 && pid <= INT32_MAX)
            return observe(int(pid));
    }
    fputs("usage: workload show [PID] | workload run PROGRAM [ARG ...]\n", stderr);
    return 2;
}

#pragma once
#include <mqueue.h>
#include <time.h>
#include <sys/eventfd.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <tunix/confinement.h>
#include <tunix/capability.h>
#include <tunix/process_info.h>
#include <tunix/jit.h>
#include <tunix/mount_namespace.h>
#include <sys/prctl.h>

namespace worker_test {
constexpr int key = 0x6e51;
constexpr uint64_t access = TU_ALLOW_NAMED_IPC | TU_ALLOW_CHILDREN;
constexpr uint64_t channel = TU_RIGHT_READ | TU_RIGHT_WRITE | TU_RIGHT_POLL | TU_RIGHT_STAT;
constexpr char name[] = "/worker-test";

inline uint64_t cpu_time() {
    timespec t{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t))
        _exit(30);
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

// The supervisor samples the live account while this job waits on its
// preallocated resume counter.
inline int job() {
    int ends[2];
    if (!pipe(ends) || errno != ENOMEM)
        return 31;
    const auto length = 2 * 1024 * 1024;
    auto* p = static_cast<unsigned char*>(
        mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    if (p == MAP_FAILED || madvise(p, length, MADV_HUGEPAGE))
        return 32;
    for (unsigned i = 0; i < length; i += 4096)
        p[i] = 47;
    const auto end = cpu_time() + 12000000;
    while (cpu_time() < end)
        for (unsigned i = 0; i < 5000; ++i)
            asm volatile("" ::: "memory");
    eventfd_t answer;
    if (eventfd_write(130, 1) || eventfd_read(131, &answer) || answer != 1)
        return 33;
    for (unsigned i = 0; i < length; i += 4096)
        if (p[i] != 47)
            return 34;
    return 0;
}

inline int probe() {
    tunix_confinement policy{};
    if (tunix_confinement_get(&policy) || !policy.active || !policy.domain ||
        policy.allowed != access || getppid() || getsid(0) != getpid() || getpgrp() != getpid() ||
        prctl(PR_GET_NO_NEW_PRIVS) != 1 || tunix_jit_available())
        return 11;
    char hostname[65];
    if (gethostname(hostname, sizeof(hostname)) || strcmp(hostname, "worker.local"))
        return 22;
    struct tunix_process_query query{};
    query.version = TU_PROCESS_INFO_VERSION;
    query.bytes = sizeof(query);
    if (tunix_process_query(&query) || query.count != 1 || query.records[0].pid != getpid() ||
        query.records[0].ppid)
        return 12;
    if (open("/lib/libtest.so", O_RDONLY) >= 0 || errno != EPERM || fcntl(1, F_GETFD) >= 0 ||
        errno != EBADF)
        return 13;
    uint64_t rights;
    if (tunix_fd_rights_get(130, &rights) || rights != channel)
        return 14;
    const int fd = openat(7, "zero", O_RDONLY);
    if (fd < 0 || tunix_fd_rights_get(fd, &rights) ||
        rights != (TU_RIGHT_READ | TU_RIGHT_LOOKUP | TU_RIGHT_STAT))
        return 20;
    if (openat(7, "null", O_WRONLY) >= 0 || errno != EPERM ||
        openat(7, "../bin/child", O_RDONLY) >= 0 || errno != EPERM || fchmod(fd, 0600) >= 0 ||
        errno != EPERM)
        return 21;
    // Intentionally leave names linked. Last-member exit must release the
    // registry ownership, including a still-attached shared segment.
    int shared = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (shared < 0 || mq_open(name, O_CREAT | O_EXCL | O_RDWR, 0600u, nullptr) < 0)
        return 15;
    constexpr int create = IPC_CREAT | IPC_EXCL | 0600;
    const int segment = shmget(key, 4096, create);
    const auto memory = static_cast<int*>(shmat(segment, nullptr, 0));
    if (segment < 0 || memory == reinterpret_cast<int*>(-1) || semget(key, 1, create) < 0 ||
        msgget(key, create) < 0)
        return 16;
    *memory = 77;
    const int child = fork();
    if (child < 0)
        return 17;
    if (!child) {
        tunix_confinement inherited{};
        hostname[0] = 0;
        if (gethostname(hostname, sizeof(hostname)) || strcmp(hostname, "worker.local"))
            _exit(2);
        if (tunix_confinement_get(&inherited) || inherited.domain != policy.domain || !getppid() ||
            *memory != 77 || shmget(key, 0, 0) != segment || shm_open(name, O_RDONLY, 0) < 0)
            _exit(1);
        *memory = 78;
        _exit(0);
    }
    int status;
    if (waitpid(child, &status, 0) != child || status || *memory != 78)
        return 18;
    return write(130, &policy.domain, sizeof(policy.domain)) == sizeof(policy.domain) ? 0 : 19;
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <mqueue.h>
#include <signal.h>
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
constexpr uint64_t access =
    TU_ALLOW_NAMED_IPC | TU_ALLOW_CHILDREN | TU_ALLOW_SIGNAL_CHILDREN | TU_ALLOW_DOMAIN_INFO;
constexpr uint64_t channel = TU_RIGHT_READ | TU_RIGHT_WRITE | TU_RIGHT_POLL | TU_RIGHT_STAT;
constexpr char name[] = "/worker-test";

// The executable and library are outside the new /dev root, so reaching
// this code also verifies that explicit image grants still work.
inline int rooted() {
    char path[32];
    if (!getcwd(path, sizeof(path)) || strcmp(path, "/"))
        return 81;
    const char* names[]{"null", "/null", "/../../null"};
    for (auto name : names) {
        const int fd = open(name, O_RDONLY);
        if (fd < 0 || close(fd))
            return 82;
    }
    if (chdir("../../..") || !getcwd(path, sizeof(path)) || strcmp(path, "/"))
        return 83;
    if (open("/bin/child", O_RDONLY) >= 0 || errno != ENOENT ||
        open("../bin/child", O_RDONLY) >= 0 || errno != ENOENT)
        return 84;
    // FD 7 is explicitly delegated from the original namespace.
    const int fd = openat(7, "null", O_RDONLY);
    if (fd < 0 || close(fd) || openat(7, "../bin/child", O_RDONLY) >= 0 || errno != EPERM)
        return 85;
    if (!fchdir(7) || errno != EXDEV)
        return 86;

    // Narrow the read-only /dev root to /dev/disk. The first worker's
    // own directory opens have already lost every mutation right.
    char program[] = "child", option[] = "--nested-root";
    char* arguments[]{program, option, nullptr};
    tunix_worker_library lib{"/lib/libtest.so", 10, 0};
    tunix_worker request{TU_CONFINEMENT_VERSION,
                         sizeof(tunix_worker),
                         TU_ALLOW_PATHS,
                         8,
                         9,
                         open("/disk", O_DIRECTORY | O_RDONLY),
                         TU_WORKER_ROOT_FD,
                         arguments,
                         nullptr,
                         nullptr,
                         0,
                         &lib,
                         1,
                         nullptr};
    if (request.mounts < 0)
        return 87;
    const auto child = tunix_worker_spawn(&request);
    int status;
    if (child <= 0 || waitpid(child, &status, 0) != child || status)
        return 88;
    // The second child lives in a distinct domain. A supervisor can
    // terminate it even without enumeration or domain-wide control.
    char hold[] = "--supervised";
    arguments[1] = hold;
    const auto sleeper = tunix_worker_spawn(&request);
    if (sleeper <= 0 || kill(sleeper, 0) || kill(sleeper, SIGKILL) ||
        waitpid(sleeper, &status, 0) != sleeper || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGKILL || !kill(sleeper, 0) || errno != EPERM)
        return 90;
    return 0;
}

inline int nested_root() {
    const int fd = open("/by-uuid", O_DIRECTORY | O_RDONLY);
    if (fd < 0 || close(fd) || open("../null", O_RDONLY) >= 0 || errno != ENOENT)
        return 89;
    return 0;
}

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
    // An explicit PID uses the same domain visibility as enumeration.
    query.after = 0;
    query.pid = 1;
    if (tunix_process_query(&query) || query.count)
        return 27;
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
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGRTMIN);
    if (sigprocmask(SIG_BLOCK, &signals, nullptr))
        return 23;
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
        siginfo_t info{};
        const timespec deadline{3, 0};
        if (kill(getppid(), 0) != -1 || errno != EPERM ||
            sigtimedwait(&signals, &info, &deadline) != SIGRTMIN || info.si_code != SI_QUEUE ||
            info.si_pid != getppid() || info.si_value.sival_int != 73)
            _exit(3);
        *memory = 78;
        _exit(0);
    }
    if (kill(0, 0) != -1 || errno != EPERM || kill(-1, 0) != -1 || errno != EPERM ||
        tgkill(child, child, 0) != -1 || errno != EPERM || kill(child, 0) ||
        sigqueue(child, SIGRTMIN, {.sival_int = 73}))
        return 24;
    int status;
    if (waitpid(child, &status, 0) != child || status || *memory != 78)
        return 18;
    // Dropping observation is independent of signal authority and IPC.
    query = {};
    query.version = TU_PROCESS_INFO_VERSION;
    query.bytes = sizeof(query);
    if (tunix_confine(access & ~TU_ALLOW_DOMAIN_INFO) || !tunix_process_query(&query) ||
        errno != EPERM)
        return 25;
    query.pid = getpid();
    if (tunix_process_query(&query) || query.count != 1)
        return 26;
    return write(130, &policy.domain, sizeof(policy.domain)) == sizeof(policy.domain) ? 0 : 19;
}
}

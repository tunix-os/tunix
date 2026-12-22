// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/workload.h>
#include <tunix/login.h>
#include <tunix/mount_namespace.h>
#include <stdlib.h>
#include <tunix/checked_copy.h>
#include <tunix/exec_limits.h>
#include <tunix/clock_page.hpp>
#include <sys/auxv.h>
#include <tunix.h>
#include <tunix/aio.h>
#include <tunix/process_info.h>
#include <tunix/usage.h>
#include <time.h>
#include <string.h>
#include <pthread.h>
#include <sys/resource.h>
#include <tunix/capability.h>
#include <tunix/affinity.h>
#include <sys/time.h>
#include <unistd.h>
#include <tunix/jit.h>
#include <tunix/confinement.h>
#include <sys/prctl.h>
#include "vm_layout.hpp"
#if TUNIX_SELF_TESTS
#include "worker.hpp"
#endif

extern "C" int shared_answer();
extern "C" void loader_tests();
extern "C" void loadable_adapter_tests(int);
__attribute__((used)) int (*const linked_function)() = shared_answer;

namespace {
int tls_anchor = 29;
alignas(64) __thread uint64_t executable_tls = 0x123456789abcdef0ull;
alignas(128) __thread uint8_t executable_zero[129];
__thread int* executable_pointer = &tls_anchor;

void* check_thread_tls(void*) {
    if (executable_tls != 0x123456789abcdef0ull || errno || executable_pointer != &tls_anchor ||
        *executable_pointer != 29 || (uintptr_t(executable_zero) & 127))
        _exit(94);
    for (auto byte : executable_zero)
        if (byte)
            _exit(95);
    // The DSO constructor changed only the initial thread's TLS to 38. A new
    // thread must see its pristine 37 while using a different module offset.
    if (shared_answer() != 41)
        _exit(96);
    executable_tls = 17;
    executable_zero[0] = 18;
    return executable_pointer;
}

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
}

extern "C" int main(int argc, char** argv, char** envp) {
#if TUNIX_SELF_TESTS
    if (argc == 2 && equal(argv[1], "--supervised")) {
        sleep(3);
        return 91;
    }
    if (argc == 2 && equal(argv[1], "--nested-root"))
        return worker_test::nested_root();
    if (argc == 2 && equal(argv[1], "--root-worker"))
        return worker_test::rooted();
    if (argc == 2 && equal(argv[1], "--budget-worker"))
        return worker_test::job();
    if (argc == 2 && equal(argv[1], "--isolated-worker"))
        return worker_test::probe();
    if (argc == 2 && equal(argv[1], "--confine")) {
        tunix_confinement state{};
        const auto expected =
            TU_ALLOW_ALL & ~(TU_ALLOW_NETWORK | TU_ALLOW_RESOLVE | TU_ALLOW_MUTATE_PATHS |
                             TU_ALLOW_SIGNAL_CHILDREN | TU_ALLOW_DOMAIN_INFO);
        return tunix_confinement_get(&state) || !state.active || state.allowed != expected ||
               fcntl(55, F_GETFD) >= 0 || errno != EBADF || open("/dev/null", O_WRONLY) >= 0 ||
               errno != EPERM;
    }
    if (argc == 2 && equal(argv[1], "--jit-ceiling")) {
        if (tunix_confine(TU_ALLOW_JIT))
            return 100 + errno;
        if (tunix_jit_available() != 1)
            return 1;
        auto* draft = tunix_jit_allocate(4096);
        if (draft == MAP_FAILED)
            return 150 + errno;
        if (tunix_confine(0) || tunix_jit_available())
            return 2;
        return tunix_jit_publish(draft, 4096) < 0 && errno == EACCES ? 0 : 3;
    }
    if (argc == 2 && equal(argv[1], "--vm-layout")) {
        auto* heap = malloc(8192);
        auto* area =
            mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        auto* code = tunix_jit_allocate(4096);
        uintptr_t shadow = 0;
        asm volatile("rdsspq %0" : "+r"(shadow));
        if (area == MAP_FAILED || !heap || code == MAP_FAILED || prctl(PR_GET_THP_DISABLE) != 3)
            return 93;
        ExecLayout layout{getauxval(AT_ENTRY),
                          getauxval(AT_BASE),
                          uintptr_t(linked_function),
                          uintptr_t(&argc),
                          uintptr_t(&executable_tls),
                          shadow,
                          uintptr_t(heap),
                          uintptr_t(area),
                          getauxval(TU_AT_CHECKED_COPY_V1),
                          uintptr_t(code)};
        return write(3, &layout, sizeof(layout)) == sizeof(layout) ? 0 : 92;
    }
#endif
    if (argc == 1 && !*argv[0] && !argv[1] && envp[0] && equal(envp[0], "EXEC_EMPTY=1") && !envp[1])
        return 0;
    if (argc == 2 && equal(argv[1], "exec-large-environment")) {
        for (unsigned i = 0; i != 8; ++i) {
            const auto* word = envp[i];
            if (!word || strncmp(word, "PAYLOAD=", 8) || strlen(word) != TU_ARG_STR_MAX - 1 ||
                word[TU_ARG_STR_MAX - 2] != 'x')
                return 98;
        }
        return envp[8] ? 98 : 0;
    }
    if (argc == 2 && equal(argv[1], "execvpe-environment")) {
        const auto* value = getenv("EXECVPE_TEST");
        const auto* path = getenv("PATH");
        return value && equal(value, "child") && path && equal(path, "/no-such-directory") ? 0 : 98;
    }
    if (argc == 3 && equal(argv[1], "workload-identity")) {
        struct tunix_workload_sample row{};
        row.version = TUNIX_WORKLOAD_VERSION;
        row.size = sizeof(row);
        return tunix_workload_sample(&row) || row.kind != TU_WORKLOAD_APP ||
                       row.identity != strtoull(argv[2], nullptr, 10)
                   ? 98
                   : 0;
    }
    if (argc == 2 && !strcmp(argv[1], "login-identity")) {
        tunix_login_identity identity{};
        identity.version = TUNIX_LOGIN_VERSION;
        identity.size = sizeof(identity);
        char name[33];
        return getuid() != 1000 || tunix_login_control(TU_LOGIN_GET, &identity) ||
                       identity.uid != 1000 || !identity.identity ||
                       getlogin_r(name, sizeof(name)) || strcmp(name, "alice")
                   ? 96
                   : 0;
    }

    if (argc == 2 && (!strcmp(argv[1], "--stack-limit") || !strcmp(argv[1], "--stack-unlimited"))) {
        const bool unlimited = !strcmp(argv[1], "--stack-unlimited");
        rlimit limit{};
        pthread_attr_t attr;
        size_t bytes = 0;
        if (getrlimit(RLIMIT_STACK, &limit) || pthread_attr_init(&attr) ||
            pthread_attr_getstacksize(&attr, &bytes) ||
            limit.rlim_cur != (unlimited ? RLIM_INFINITY : 3 * 1024 * 1024) ||
            bytes != (unlimited ? 2u : 3u) * 1024 * 1024)
            return 97;
        pthread_attr_destroy(&attr);
        return 0;
    }
    if (argc == 2 && equal(argv[1], "interval-timer")) {
        itimerval value;
        struct sigaction action;
        return getitimer(ITIMER_REAL, &value) ||
                       (!value.it_value.tv_sec && !value.it_value.tv_usec) ||
                       sigaction(SIGALRM, nullptr, &action) || action.sa_handler != SIG_DFL ||
                       !alarm(0)
                   ? 98
                   : 0;
    }
    if (argc == 2 && equal(argv[1], "cpu-limit")) {
        rlimit limit{};
        if (getrlimit(RLIMIT_CPU, &limit) || limit.rlim_cur != 1 ||
            limit.rlim_max != RLIM_INFINITY || clock() < CLOCKS_PER_SEC / 8)
            return 98;
        alarm(8);
        for (;;)
            asm volatile("pause");
    }
    if (argc == 2 && equal(argv[1], "aio-exec")) {
        return tunix_syscall6(TU_AIO, TU_AIO_ERROR, 0x12345, 0, 0, 0, 0) == -TU_EINVAL ? 0 : 99;
    }
    if (argc == 2 && equal(argv[1], "callback-exec")) {
        itimerspec current{};
        return timer_gettime(1, &current) == -1 && errno == EINVAL ? 0 : 99;
    }
    if (argc == 2 && equal(argv[1], "fast-clock")) {
        timespec t{};
        return !getauxval(tunix::clock::auxiliary) || clock_gettime(CLOCK_MONOTONIC, &t);
    }
    if (argc == 4 && equal(argv[1], "thread-affinity")) {
        tunix_thread_affinity request{};
        return tunix_syscall6(TU_THREAD_AFFINITY, TU_AFFINITY_GET, uintptr_t(&request), 0, 0, 0,
                              0) ||
                       request.mask != strtoull(argv[2], nullptr, 10) ||
                       request.allowed != strtoull(argv[3], nullptr, 10)
                   ? 110
                   : 0;
    }
    if (argc == 2 && equal(argv[1], "fair-controls-test"))
        return getpriority(PRIO_PROCESS, 0) != 5 ||
                       tunix_sched_get_latency(0) != TU_LATENCY_INTERACTIVE ||
                       tunix_sched_get_latency(1) != TU_LATENCY_BATCH
                   ? 113
                   : 0;
    if (argc == 4 && equal(argv[1], "schedule-test")) {
        int policy = -1;
        sched_param parameter{};
        return pthread_getschedparam(pthread_self(), &policy, &parameter) ||
                       policy != atoi(argv[2]) || parameter.sched_priority != atoi(argv[3])
                   ? 112
                   : 0;
    }
    if (argc == 2 && equal(argv[1], "spawn-test")) {
        sigset_t mask;
        unsigned char byte = 1;
        const char* value = getenv("TUNIX_SPAWN");
        return value && !strcmp(value, "ok") && getpgrp() == getpid() &&
                       !sigprocmask(SIG_SETMASK, nullptr, &mask) &&
                       (mask & (1ull << (SIGUSR1 - 1))) && fcntl(9, F_GETFD) == -1 &&
                       errno == EBADF && read(10, &byte, 1) == 1 && byte == 0
                   ? 0
                   : 109;
    }

    if (argc == 3 && equal(argv[1], "service-adapter")) {
        loadable_adapter_tests(atoi(argv[2]));
        return 0;
    }
    if (argc == 3 && equal(argv[1], "service-stream")) {
        const int fd = atoi(argv[2]);
        char data[4];
        return write(fd, "exec", 4) == 4 && read(fd, data, sizeof(data)) == 4 &&
                       !memcmp(data, "exec", 4)
                   ? 0
                   : 83;
    }
    if (argc == 3 && equal(argv[1], "mount-namespace")) {
        tunix_namespace_info info{};
        return tunix_namespace_query(TU_NS_CURRENT, &info) ||
                       info.identity != strtoull(argv[2], nullptr, 10)
                   ? 81
                   : 0;
    }
    if (argc == 2 && equal(argv[1], "filesystem-context")) {
        char cwd[64];
        return getcwd(cwd, sizeof(cwd)) == cwd && equal(cwd, "/") && umask(0037) == 0037 ? 0 : 97;
    }
    if (argc == 2 && equal(argv[1], "loader-test")) {
        loader_tests();
        return 0;
    }
    uint32_t pkru, unused;
    asm volatile("rdpkru" : "=a"(pkru), "=d"(unused) : "c"(0));
    if (pkru)
        return 5;
    uint32_t mxcsr;
    uint16_t control;
    asm volatile("stmxcsr %0; fnstcw %1" : "=m"(mxcsr), "=m"(control));
    if (mxcsr != 0x1f80 || control != 0x037f)
        return 3;
#if TUNIX_SELF_TESTS || TUNIX_PROCESS_INFO_TEST
    if (argc == 3 && equal(argv[1], "metadata-args")) {
        struct tunix_process_query_v3 query{};
        query.version = 3;
        query.bytes = sizeof(query);
        query.pid = getpid();
        if (tunix_process_query_v3(&query) || query.count != 1)
            return 90;
        const auto snapshot = query.records[0];
        if (!(snapshot.base.base.valid & TU_PROCESS_ARGS_VALID) ||
            !(snapshot.base.base.valid & TU_PROCESS_ARGS_TRUNCATED) ||
            strlen(snapshot.args) != TU_PROCESS_INFO_ARGS - 1 ||
            strncmp(snapshot.args, "child metadata-args ", 20) || strstr(snapshot.args, "SECRET") ||
            snapshot.base.base.image_epoch < 2)
            return 91;
        argv[2][0] = 'y'; // Observation is an installed-image snapshot, not live pointer chasing.
        char* bad_args[] = {const_cast<char*>("failed-exec"), nullptr};
        execve("/no-such-image", bad_args, envp);
        query.after = query.limit = 0;
        if (tunix_process_query_v3(&query) || query.count != 1 ||
            strcmp(query.records[0].args, snapshot.args))
            return 92;
        return 0;
    }
    if (argc == 2 && equal(argv[1], "clock-thread-rekey")) {
        clockid_t old_leader;
        timespec value;
        if (read(198, &old_leader, sizeof(old_leader)) != sizeof(old_leader))
            return 94;
        close(198);
        return clock_gettime(old_leader, &value) == -1 && errno == EINVAL ? 0 : 93;
    }
    if (argc == 2 && equal(argv[1], "accounting")) {
        tunix_process_info_v2 before{};
        if (read(197, &before, sizeof(before)) != sizeof(before))
            return 97;
        clockid_t inherited_clock;
        timespec time;
        if (read(197, &inherited_clock, sizeof(inherited_clock)) != sizeof(inherited_clock) ||
            clock_gettime(inherited_clock, &time) ||
            uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec < before.user_ns + before.kernel_ns)
            return 95;
        close(197);
        struct tunix_process_query_v2 query{};
        query.version = 2;
        query.bytes = sizeof(query);
        query.pid = getpid();
        if (tunix_process_query_v2(&query) || query.count != 1)
            return 98;
        tunix_usage usage{TU_USAGE_VERSION, sizeof(usage), TU_USAGE_PROCESS, 0, 0, 0, 0, 0, 0, 0};
        if (tunix_usage_query(&usage) || usage.user_ns < before.user_ns ||
            usage.kernel_ns < before.kernel_ns)
            return 96;
        const auto& after = query.records[0];
        return (after.base.valid & TU_PROCESS_CPU_VALID) &&
                       after.base.incarnation == before.base.incarnation &&
                       after.base.started_ns == before.base.started_ns &&
                       after.base.image_epoch > before.base.image_epoch &&
                       after.user_ns >= before.user_ns && after.kernel_ns >= before.kernel_ns
                   ? 0
                   : 99;
    }
#endif
#if TUNIX_SELF_TESTS
    if (argc == 2 && equal(argv[1], "checked-copy")) {
        char result[8];
        return getauxval(TU_AT_CHECKED_COPY_V1) && !tunix_copy_checked(result, "exec", 5) &&
                       equal(result, "exec") &&
                       tunix_copy_checked(result, reinterpret_cast<void*>(1), 1) == 1
                   ? 43
                   : 99;
    }
    if (argc == 2 && equal(argv[1], "credentials")) {
        uid_t real, effective, saved;
        gid_t groups[2];
        if (getresuid(&real, &effective, &saved) || real != 1000 || effective != 1000 ||
            saved != 1000 || getgid() != 2000 || getegid() != 2000 || getgroups(2, groups) != 2 ||
            groups[0] != 10 || groups[1] != 11)
            return 88;
        return 44;
    }
    if (argc == 2 && equal(argv[1], "rights")) {
        uint64_t rights;
        char byte;
        if (tunix_fd_rights_get(200, &rights) || rights != (TU_RIGHT_READ | TU_RIGHT_STAT) ||
            read(200, &byte, 1) != 1 || lseek(200, 0, SEEK_SET) != -1 || errno != EPERM ||
            fcntl(201, F_GETFD) != -1 || errno != EBADF || fcntl(TU_OPEN_MAX - 1, F_GETFD) != -1 ||
            errno != EBADF)
            return 91;
        return 43;
    }
    if (argc == 2 && equal(argv[1], "sparse-descriptors")) {
        char byte = 1;
        return fcntl(1024, F_GETFD) == -1 && errno == EBADF && fcntl(5119, F_GETFD) == -1 &&
                       errno == EBADF && fcntl((1 << 20) - 1, F_GETFD) == 0 &&
                       read(8192, &byte, 1) == 1 && !byte
                   ? 0
                   : 92;
    }
#endif
    if (argc != 2 || !equal(argv[1], "test") || !envp[0] || !equal(envp[0], "TUNIX_TEST=1") ||
        getpid() != gettid())
        return 1;
    if (fcntl(3, F_GETFD) != -1 || errno != EBADF || write(3, "x", 1) != -1 || errno != EBADF)
        return 2;
    const int zero = open("/dev/zero", O_RDONLY);
    if (zero < 0 ||
        read(zero, const_cast<void*>(static_cast<const void*>(&linked_function)),
             sizeof(linked_function)) != -1 ||
        errno != EFAULT)
        return 4;
    close(zero);
    executable_tls = 33;
    executable_zero[0] = 34;
    executable_pointer = nullptr;
    pthread_t thread;
    void* result;
    if (pthread_create(&thread, nullptr, check_thread_tls, nullptr) ||
        pthread_join(thread, &result) || result != &tls_anchor || executable_tls != 33 ||
        executable_zero[0] != 34 || executable_pointer)
        return 6;

#if TUNIX_SELF_TESTS
    loader_tests();
#endif
    return linked_function();
}

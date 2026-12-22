// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/resource.h>
#include <time.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <unistd.h>
#if TUNIX_SELF_TESTS
extern "C" size_t __tunix_thread_storage(int);
extern "C" uintptr_t __stack_chk_guard;

namespace {
void check(bool ok, const char* message) {
    if (!ok) {
        write(2, "pthread: FAILED ", 16);
        write(2, message, strlen(message));
        write(2, "\n", 1);
        _exit(99);
    }
}

#include "thread_affinity.hpp"

alignas(64) __thread uint64_t initialized = 0x123456789abcdef0ull;
alignas(64) __thread uint8_t zeroed[137];
pthread_key_t key;
uint32_t destructor_calls;
uint32_t gate;

void destructor(void* value) {
    check(pthread_getspecific(key) == nullptr, "key cleared before destructor");
    __atomic_add_fetch(&destructor_calls, 1u, __ATOMIC_RELAXED);
    if (uintptr_t(value) < 9)
        check(!pthread_setspecific(key, reinterpret_cast<void*>(uintptr_t(value) + 1)),
              "destructor repopulation");
}

uintptr_t tls_stack_guard() {
    uintptr_t guard;
    asm volatile("movq %%fs:0x28, %0" : "=r"(guard));
    return guard;
}

void* run(void* value) {
    check(tls_stack_guard() == __stack_chk_guard, "pthread stack protector guard");
    check(initialized == 0x123456789abcdef0ull, "fresh initialized TLS");
    check(!(uintptr_t(&initialized) & 63), "TLS alignment");
    for (auto b : zeroed)
        check(b == 0, "fresh tbss");
    check(errno == 0, "fresh errno");
    sigset_t mask;
    check(!pthread_sigmask(SIG_SETMASK, nullptr, &mask) && sigismember(&mask, SIGUSR1),
          "inherited signal mask");
    uint16_t control;
    uint32_t mxcsr;
    asm volatile("fnstcw %0; stmxcsr %1" : "=m"(control), "=m"(mxcsr));
    check(control == 0x077f && mxcsr == 0x3f80, "inherited FP environment");
    uint32_t pkru, unused;
    asm volatile("rdpkru" : "=a"(pkru), "=d"(unused) : "c"(0));
    check(pkru == 0xc, "inherited PKRU");
    check(pthread_self() && pthread_equal(pthread_self(), pthread_self()), "thread identity");
    check(pthread_join(pthread_self(), nullptr) == EDEADLK, "self join");
    initialized = uintptr_t(value);
    zeroed[13] = 1;
    errno = 73;
    check(!pthread_setspecific(key, reinterpret_cast<void*>(1)), "key set");
    for (unsigned i = 0; i < 8; ++i)
        sched_yield();
    check(initialized == uintptr_t(value) && errno == 73 && zeroed[13] == 1, "TLS isolation");
    return value;
}

void* blocked(void* value) {
    while (!__atomic_load_n(&gate, __ATOMIC_ACQUIRE))
        futex(&gate, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, nullptr);
    return value;
}

void open_gate() {
    __atomic_store_n(&gate, 1u, __ATOMIC_RELEASE);
    futex(&gate, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, INT32_MAX, nullptr);
}

struct Race {
    pthread_t victim;
    bool detach;
    int result;
};

void* compete(void* p) {
    auto& r = *static_cast<Race*>(p);
    r.result = r.detach ? pthread_detach(r.victim) : pthread_join(r.victim, nullptr);
    return nullptr;
}

void* fork_in_thread(void*) {
    const auto identity = pthread_self();
    const auto pid = fork();
    check(pid >= 0, "pthread fork");
    if (!pid) {
        check(pthread_self() == identity, "fork preserves pthread identity");
        pthread_t t;
        check(!pthread_create(&t, nullptr, blocked, nullptr) && !pthread_join(t, nullptr),
              "fork child recreates reaper and registry");
        _exit(0);
    }
    int status;
    check(waitpid(pid, &status, 0) == pid && !status, "pthread fork child");
    return nullptr;
}

void process_finalizer() {
    _exit(17); // Parent requires this status: last pthread_exit must run atexit.
}

__attribute__((noinline)) uintptr_t exhaust_stack(unsigned depth) {
    volatile uint8_t bytes[4096];
    bytes[0] = depth;
    const auto nested = depth ? exhaust_stack(depth - 1) : 0;
    return bytes[0] + nested;
}

void* overflow(void*) {
    return reinterpret_cast<void*>(exhaust_stack(32));
}

void* exit_initial(void* p) {
    void* result = nullptr;
    check(!pthread_join(uintptr_t(p), &result) && result == reinterpret_cast<void*>(0xabcdef01),
          "join initial thread");
    return nullptr;
}

void fair_share_test() {
    if (sched_get_priority_max(SCHED_FIFO) < 0)
        return;
    int start[2][2], result[2];
    check(!pipe(start[0]) && !pipe(start[1]) && !pipe(result), "fair share pipes");
    pid_t competitors[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        competitors[i] = fork();
        check(competitors[i] >= 0, "fork fair competitor");
        if (competitors[i])
            continue;
        cpu_set_t available{};
        check(!pthread_getaffinity_np(pthread_self(), sizeof(available), &available),
              "read fair fixture placement");
        const auto cpu = unsigned(__builtin_ctzll(available.__bits));
        CPU_ZERO(&available);
        CPU_SET(cpu, &available);
        check(!pthread_setaffinity_np(pthread_self(), sizeof(available), &available),
              "place both fair competitors on one CPU");
        timespec start_time{};
        check(read(start[i][0], &start_time, sizeof(start_time)) == sizeof(start_time) &&
                  !clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &start_time, nullptr),
              "align fair competitor start");
        auto ns = [](clockid_t clock) {
            timespec t{};
            check(!clock_gettime(clock, &t), "fair share clock");
            return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
        };
        const auto before = ns(CLOCK_PROCESS_CPUTIME_ID);
        const auto end = uint64_t(start_time.tv_sec) * 1000000000 + start_time.tv_nsec + 600000000;
        while (ns(CLOCK_MONOTONIC) < end)
            asm volatile("pause");
        const uint64_t report[]{i, ns(CLOCK_PROCESS_CPUTIME_ID) - before};
        check(write(result[1], report, sizeof(report)) == sizeof(report), "report fair service");
        _exit(0);
    }
    check(!setpriority(PRIO_PROCESS, competitors[1], 5), "reweight existing competitor");
    timespec begin{};
    check(!clock_gettime(CLOCK_MONOTONIC, &begin), "read common start clock");
    begin.tv_nsec += 100000000;
    if (begin.tv_nsec >= 1000000000) {
        begin.tv_nsec -= 1000000000;
        ++begin.tv_sec;
    }
    for (auto& channel : start)
        check(write(channel[1], &begin, sizeof(begin)) == sizeof(begin), "release fair competitor");
    uint64_t service[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t report[2]{};
        check(read(result[0], report, sizeof(report)) == sizeof(report) && report[0] < 2 &&
                  !service[report[0]],
              "read fair competitor report");
        service[report[0]] = report[1];
        int status;
        check(waitpid(competitors[i], &status, 0) == competitors[i] && !status,
              "retire fair competitor");
        close(start[i][0]);
        close(start[i][1]);
    }
    close(result[0]);
    close(result[1]);
    check(service[0] + service[1] >= 250000000 && service[0] * 10 >= service[1] * 25 &&
              service[0] * 10 <= service[1] * 37,
          "live CPU shares follow 1024:335 weights");
    printf("userspace: live fair CPU shares passed (%llu/%llu ns)\n",
           (unsigned long long)service[0], (unsigned long long)service[1]);
}

void fair_controls_tests() {
    if (sched_get_priority_max(SCHED_FIFO) < 0)
        return;
    const auto parent = getpid();
    const auto child = fork();
    check(child >= 0, "fork fair controls fixture");
    if (!child) {
        check(getpriority(PRIO_PROCESS, 0) == 0 && setsid() == getpid(),
              "fresh process nice and group");
        check(!setpriority(PRIO_PROCESS, 0, -100), "clamp minimum nice");
        check(getpriority(PRIO_PROCESS, 0) == -20, "minimum nice value");
        check(!setpriority(PRIO_PGRP, 0, -1), "set nice for private process group");
        errno = 0;
        check(getpriority(PRIO_PROCESS, 0) == -1 && !errno, "negative nice is not errno");
        check(!setpriority(PRIO_PROCESS, 0, 4), "set live nice");

        pthread_t thread;
        auto inspect = [](void*) -> void* {
            check(tunix_sched_get_latency(0) == TU_LATENCY_BATCH &&
                      getpriority(PRIO_PROCESS, 0) == 4,
                  "new thread inherits process controls");
            check(!tunix_sched_set_latency(TU_LATENCY_INTERACTIVE, 0),
                  "new thread overrides its own hint");
            return nullptr;
        };
        check(!tunix_sched_set_latency(TU_LATENCY_BATCH, 1) &&
                  !pthread_create(&thread, nullptr, inspect, nullptr) &&
                  !pthread_join(thread, nullptr) && tunix_sched_get_latency(0) == TU_LATENCY_AUTO,
              "thread and process hints are independent");
        check(!tunix_sched_set_latency(TU_LATENCY_INTERACTIVE, 0), "set current latency hint");

        const rlimit limit{18, 18}; // May raise priority to nice 2.
        check(!setrlimit(RLIMIT_NICE, &limit) && !setuid(1234),
              "delegate nice floor and drop authority");
        check(setpriority(PRIO_PROCESS, parent, 4) == -1 && errno == EPERM,
              "foreign UID cannot renice");
        check(setpriority(PRIO_PROCESS, 0, 1) == -1 && errno == EACCES, "nice floor enforced");
        check(nice(-2) == 2 && getpriority(PRIO_USER, 0) == 2 && getpriority(PRIO_PGRP, 0) == 2,
              "nice adjustment and selectors");
        check(!setpriority(PRIO_USER, 0, 5) && getpriority(PRIO_PROCESS, 0) == 5,
              "same UID can lower priority");
        const auto descendant = fork();
        check(descendant >= 0, "fork controlled process");
        if (!descendant) {
            rlimit inherited{};
            check(getpriority(PRIO_PROCESS, 0) == 5 &&
                      tunix_sched_get_latency(0) == TU_LATENCY_INTERACTIVE &&
                      tunix_sched_get_latency(1) == TU_LATENCY_BATCH &&
                      !getrlimit(RLIMIT_NICE, &inherited) && inherited.rlim_cur == 18 &&
                      inherited.rlim_max == 18,
                  "fair controls inherited on fork");
            char image[] = "child", mode[] = "fair-controls-test";
            char* args[]{image, mode, nullptr};
            execv("/bin/child", args);
            _exit(98);
        }
        int status;
        check(waitpid(descendant, &status, 0) == descendant && !status,
              "fair controls retained on exec");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status && getpriority(PRIO_PROCESS, 0) == 0,
          "fair controls isolation and inheritance");
    puts("userspace: fair niceness with resource authority and latency hints passed");
}

void realtime_scheduling_tests() {
    if (sched_get_priority_max(SCHED_FIFO) < 0)
        return; // Experimental scheduler profiles implement the ordinary class only.
    check(sched_get_priority_min(SCHED_OTHER) == 0 && sched_get_priority_min(SCHED_RR) == 1 &&
              sched_get_priority_max(SCHED_RR) == 99,
          "runtime policy ranges");
    const auto self = pthread_self();
    int policy = -1;
    sched_param priority{6};
    check(!pthread_setschedparam(self, SCHED_RR, &priority) && !pthread_setschedprio(self, 7) &&
              !pthread_getschedparam(self, &policy, &priority) && policy == SCHED_RR &&
              priority.sched_priority == 7,
          "change and inspect realtime self");
    timespec quantum{};
    check(sysconf(_SC_PRIORITY_SCHEDULING) == 200809L &&
              sysconf(_SC_THREAD_PRIORITY_SCHEDULING) == 200809L &&
              sched_getscheduler(0) == SCHED_RR && !sched_getparam(0, &priority) &&
              priority.sched_priority == 7 && !sched_rr_get_interval(0, &quantum) &&
              quantum.tv_sec == 0 && quantum.tv_nsec == 5000000,
          "process scheduling queries");

    struct Expected {
        int policy, priority;
    };

    auto inspect = [](void* pointer) -> void* {
        const auto& expected = *static_cast<const Expected*>(pointer);
        int policy = -1;
        sched_param priority{};
        check(!pthread_getschedparam(pthread_self(), &policy, &priority) &&
                  policy == expected.policy && priority.sched_priority == expected.priority,
              "schedule was applied before child entry");
        return nullptr;
    };

    pthread_t child_thread;
    Expected inherited{SCHED_RR, 7}, ordinary{SCHED_OTHER, 0}, fifo{SCHED_FIFO, 8};
    check(!pthread_create(&child_thread, nullptr, inspect, &inherited) &&
              !pthread_join(child_thread, nullptr),
          "pthread inherited realtime policy");
    pthread_attr_t attr;
    check(!pthread_attr_init(&attr) &&
              !pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED) &&
              !pthread_create(&child_thread, &attr, inspect, &ordinary) &&
              !pthread_join(child_thread, nullptr),
          "explicit ordinary child of realtime parent");
    priority.sched_priority = 8;
    check(!pthread_attr_setschedpolicy(&attr, SCHED_FIFO) &&
              !pthread_attr_setschedparam(&attr, &priority) &&
              !pthread_create(&child_thread, &attr, inspect, &fifo) &&
              !pthread_join(child_thread, nullptr),
          "explicit realtime child");

    const pid_t parent = getpid();
    const auto forked = fork();
    check(forked >= 0, "fork realtime parent");
    if (!forked) {
        inspect(&inherited);
        check(!setuid(1234), "drop realtime authority in fork child");
        check(sched_getscheduler(parent) == -1 && errno == EPERM &&
                  sched_setparam(parent, &priority) == -1 && errno == EPERM,
              "foreign process scheduling authority");
        check(pthread_setschedparam(pthread_self(), SCHED_FIFO, &priority) == EPERM,
              "unprivileged realtime admission");
        check(pthread_create(&child_thread, &attr, inspect, &fifo) == EPERM,
              "denied explicit creation has no child");
        priority.sched_priority = 0;
        check(!pthread_setschedparam(pthread_self(), SCHED_OTHER, &priority),
              "unprivileged realtime demotion");
        inspect(&ordinary);
        _exit(0);
    }
    int status;
    check(waitpid(forked, &status, 0) == forked && !status, "realtime fork and admission");
    check(sched_getscheduler(forked) == -1 && errno == ESRCH, "reaped process scheduling identity");

    int gate_pipe[2];
    check(!pipe(gate_pipe), "process scheduling rendezvous");
    const auto controlled = fork();
    check(controlled >= 0, "fork remote scheduling target");
    if (!controlled) {
        close(gate_pipe[1]);
        char token;
        check(read(gate_pipe[0], &token, 1) == 1, "remote grant complete");
        inspect(&fifo);
        _exit(0);
    }
    close(gate_pipe[0]);
    priority.sched_priority = 6;
    check(!sched_setscheduler(controlled, SCHED_FIFO, &priority) &&
              sched_getscheduler(controlled) == SCHED_FIFO,
          "cross-process leader scheduling");
    priority.sched_priority = 8;
    check(!sched_setparam(controlled, &priority) && !sched_getparam(controlled, &priority) &&
              priority.sched_priority == 8 && write(gate_pipe[1], "x", 1) == 1,
          "cross-process priority update");
    close(gate_pipe[1]);
    check(waitpid(controlled, &status, 0) == controlled && !status, "remotely scheduled child");

    posix_spawnattr_t spawn;
    pid_t spawned;
    char image[] = "child", command[] = "schedule-test", fifo_policy[] = "1", rr_policy[] = "2",
         priority_value[] = "8";
    char* arguments[]{image, command, fifo_policy, priority_value, nullptr};
    char* const environment[]{nullptr};
    check(!posix_spawnattr_init(&spawn) && !posix_spawnattr_setschedpolicy(&spawn, SCHED_FIFO) &&
              !posix_spawnattr_setschedparam(&spawn, &priority) &&
              !posix_spawnattr_setflags(&spawn, POSIX_SPAWN_SETSCHEDULER) &&
              !posix_spawn(&spawned, "/bin/child", nullptr, &spawn, arguments, environment) &&
              waitpid(spawned, &status, 0) == spawned && !status,
          "spawn explicit FIFO through exec");
    arguments[2] = rr_policy;
    check(!posix_spawnattr_setflags(&spawn, POSIX_SPAWN_SETSCHEDPARAM) &&
              !posix_spawn(&spawned, "/bin/child", nullptr, &spawn, arguments, environment) &&
              waitpid(spawned, &status, 0) == spawned && !status &&
              !posix_spawnattr_destroy(&spawn),
          "spawn priority with inherited RR policy");

    priority.sched_priority = 0;
    check(!pthread_setschedparam(self, SCHED_OTHER, &priority) && !pthread_attr_destroy(&attr),
          "restore ordinary scheduler");
    puts("userspace: realtime scheduling authority and creation attributes passed");
    puts("userspace: process scheduler queries and cross-process authority passed");
}

}

extern "C" void pthread_tests() {
    const auto guard_before_fork = tls_stack_guard();
    check(guard_before_fork == __stack_chk_guard, "main thread stack protector guard");
    const auto process = fork();
    check(process >= 0, "test fork");
    if (!process) {
        check(tls_stack_guard() == guard_before_fork, "fork preserves protected frames");
        check(pthread_self() != 0, "fork survivor registration");
        affinity_test::run();
        // Exercise every failing step before the first worker is published.
        for (int fail = 0; fail < 8; ++fail) {
            const auto pid = fork();
            check(pid >= 0, "failure test fork");
            if (!pid) {
                const auto baseline = __tunix_thread_storage(fail);
                pthread_t rejected = 0;
                check(pthread_create(&rejected, nullptr, blocked, nullptr) == EAGAIN,
                      "injected create failure");
                check(__tunix_thread_storage(-1) == baseline, "creation rollback storage");
                _exit(0);
            }
            int status;
            check(waitpid(pid, &status, 0) == pid && !status, "rollback process");
        }
        const auto guard_child = fork();
        check(guard_child >= 0, "guard test fork");
        if (!guard_child) {
            pthread_attr_t guard;
            pthread_t t;
            check(!pthread_attr_init(&guard) &&
                      !pthread_attr_setstacksize(&guard, PTHREAD_STACK_MIN),
                  "guard attributes");
            check(!pthread_create(&t, &guard, overflow, nullptr), "guard thread");
            pthread_join(t, nullptr);
            _exit(98);
        }
        int guard_status;
        check(waitpid(guard_child, &guard_status, 0) == guard_child && WIFSIGNALED(guard_status) &&
                  WTERMSIG(guard_status) == SIGSEGV,
              "ordinary stack guard fault");
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGUSR1);
        check(!pthread_sigmask(SIG_BLOCK, &mask, nullptr), "creator mask");
        const uint16_t control = 0x077f;
        const uint32_t mxcsr = 0x3f80;
        asm volatile("fldcw %0; ldmxcsr %1" : : "m"(control), "m"(mxcsr));
        asm volatile("wrpkru" : : "a"(0xcu), "c"(0), "d"(0) : "memory");
        initialized = 9;
        zeroed[0] = 7;
        errno = 61;
        check(!pthread_key_create(&key, destructor), "key create");
        for (unsigned round = 0; round < 32; ++round) {
            pthread_t threads[4];
            for (unsigned i = 0; i < 4; ++i)
                check(!pthread_create(&threads[i], nullptr, run,
                                      reinterpret_cast<void*>(0xfedcba9800000000ull + i)),
                      "create");
            for (unsigned i = 0; i < 4; ++i) {
                void* result = nullptr;
                check(!pthread_join(threads[i], &result) &&
                          uintptr_t(result) == 0xfedcba9800000000ull + i,
                      "pointer result/join");
                check(pthread_join(threads[i], nullptr) == ESRCH, "stale identity");
            }
        }
        check(destructor_calls == 128 * PTHREAD_DESTRUCTOR_ITERATIONS, "destructor bound");
        check(initialized == 9 && zeroed[0] == 7 && errno == 61, "creator TLS unchanged");
        check(!pthread_key_delete(key), "key delete");
        pthread_key_t replacement;
        check(!pthread_key_create(&replacement, nullptr) && replacement != key, "key generation");
        check(pthread_setspecific(key, nullptr) == EINVAL && !pthread_getspecific(key),
              "stale key");
        check(!pthread_key_delete(replacement), "replacement delete");

        pthread_key_t many[PTHREAD_KEYS_MAX];
        unsigned acquired = 0;
        while (acquired < PTHREAD_KEYS_MAX && !pthread_key_create(&many[acquired], nullptr))
            ++acquired;
        // This process may already own keys from earlier libc fixtures.
        check(acquired >= PTHREAD_KEYS_MAX - 16 &&
                  pthread_key_create(&replacement, nullptr) == EAGAIN,
              "pthread key exhaustion");
        const auto high = many[acquired - 1];
        auto* const value = reinterpret_cast<void*>(uintptr_t(37));
        check(!pthread_setspecific(high, value) && pthread_getspecific(high) == value,
              "high pthread key value");
        pthread_t isolated;
        check(!pthread_create(
                  &isolated, nullptr,
                  [](void* opaque) -> void* {
                      const auto high_key = *static_cast<pthread_key_t*>(opaque);
                      check(!pthread_getspecific(high_key) &&
                                !pthread_setspecific(high_key, opaque) &&
                                pthread_getspecific(high_key) == opaque,
                            "demand allocation and isolation of high pthread keys");
                      return nullptr;
                  },
                  &many[acquired - 1]),
              "pthread key worker");
        check(!pthread_join(isolated, nullptr) && pthread_getspecific(high) == value,
              "high pthread key retirement leaves creator's values");
        while (acquired)
            check(!pthread_key_delete(many[--acquired]), "pthread key capacity retirement");

        pthread_attr_t a;
        check(!pthread_attr_init(&a), "attributes init");
        int setting = -1;
        sched_param param{1};
        check(!pthread_attr_getinheritsched(&a, &setting) && setting == PTHREAD_INHERIT_SCHED &&
                  !pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED) &&
                  !pthread_attr_getinheritsched(&a, &setting) && setting == PTHREAD_EXPLICIT_SCHED,
              "scheduling inheritance");
        check(!pthread_attr_setschedpolicy(&a, SCHED_RR) &&
                  !pthread_attr_getschedpolicy(&a, &setting) && setting == SCHED_RR &&
                  !pthread_attr_setschedpolicy(&a, SCHED_OTHER) &&
                  pthread_attr_setschedparam(&a, &param) == EINVAL &&
                  !pthread_attr_getschedparam(&a, &param) && !param.sched_priority &&
                  !pthread_attr_setschedparam(&a, &param),
              "ordinary scheduling priority");
        check(pthread_attr_setscope(&a, PTHREAD_SCOPE_PROCESS) == ENOTSUP &&
                  !pthread_attr_getscope(&a, &setting) && setting == PTHREAD_SCOPE_SYSTEM,
              "system scheduling scope");
        check(pthread_attr_setstacksize(&a, 1) == EINVAL, "small stack rejection");
        check(pthread_attr_setguardsize(&a, SIZE_MAX) == EINVAL, "guard overflow rejection");
        void* stack =
            mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        check(stack != MAP_FAILED && !pthread_attr_setstack(&a, stack, 65536), "caller stack");
        pthread_t t;
        gate = 0;
        check(!pthread_create(&t, &a, blocked, stack), "caller stack create");
        check(!pthread_getschedparam(t, &setting, &param) && setting == SCHED_OTHER &&
                  !param.sched_priority && !pthread_setschedparam(t, setting, &param) &&
                  pthread_setschedprio(t, 1) == EINVAL,
              "live sibling scheduling");
        open_gate();
        void* result;
        check(!pthread_join(t, &result) && result == stack, "caller stack join");
        setting = -1;
        check(pthread_getschedparam(t, &setting, &param) == ESRCH && setting == -1 &&
                  pthread_setschedprio(t, 0) == ESRCH,
              "retired scheduling identity");
        *static_cast<volatile uint8_t*>(stack) = 42;
        check(!munmap(stack, 65536), "caller retains stack ownership");
        check(!pthread_attr_destroy(&a), "attributes destroy");
        realtime_scheduling_tests();
        fair_controls_tests();
        fair_share_test();

        const size_t settled_storage = __tunix_thread_storage(-1);
        for (unsigned round = 0; round < 32; ++round) {
            gate = 0;
            check(!pthread_create(&t, nullptr, blocked, nullptr), "race target");
            Race races[2] = {{t, false, -1}, {t, true, -1}};
            pthread_t contenders[2];
            for (unsigned i = 0; i < 2; ++i)
                check(!pthread_create(&contenders[i], nullptr, compete, &races[i]), "contender");
            open_gate();
            for (auto contender : contenders)
                check(!pthread_join(contender, nullptr), "contender join");
            check((races[0].result == 0) != (races[1].result == 0), "exclusive reclamation");
        }
        // Join/detach competitors can finish before the detached victim's reaper.
        // Wait for that cleanup before taking a stable accounting baseline.
        gate = 1;
        check(!pthread_create(&t, nullptr, fork_in_thread, nullptr) && !pthread_join(t, nullptr),
              "fork from managed thread");
        const auto exec_child = fork();
        check(exec_child >= 0, "pthread exec fork");
        if (!exec_child) {
            gate = 0;
            check(!pthread_create(&t, nullptr, blocked, nullptr), "exec blocked sibling");
            char name[] = "/bin/child", argument[] = "test", environment[] = "TUNIX_TEST=1";
            char* argv[] = {name, argument, nullptr};
            char* envp[] = {environment, nullptr};
            execve(name, argv, envp);
            _exit(97);
        }
        int exec_status;
        check(waitpid(exec_child, &exec_status, 0) == exec_child && WIFEXITED(exec_status) &&
                  WEXITSTATUS(exec_status) == 42,
              "exec retires runtime and blocked siblings");
        for (unsigned attempt = 0; __tunix_thread_storage(-1) != settled_storage && attempt < 1000;
             ++attempt) {
            const timespec pause{0, 1000000};
            nanosleep(&pause, nullptr);
        }
        check(__tunix_thread_storage(-1) == settled_storage, "race victims reclaimed");
        const size_t baseline = __tunix_thread_storage(-1);
        for (int fail = 0; fail < 4; ++fail) {
            __tunix_thread_storage(fail);
            check(pthread_create(&t, nullptr, blocked, nullptr) == EAGAIN, "warm create failure");
            check(__tunix_thread_storage(-1) == baseline, "warm rollback storage");
        }
        check(!pthread_attr_init(&a) && !pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED),
              "detached attributes");
        for (unsigned round = 0; round < 32; ++round) {
            // Alternate immediate retirement during creation/scanning with
            // simultaneous bursts after maintenance has had time to park.
            // There is no kernel polling fallback to rescue a missed event.
            __atomic_store_n(&gate, round & 1, __ATOMIC_RELEASE);
            for (unsigned i = 0; i < 12; ++i)
                check(!pthread_create(&t, &a, blocked, nullptr), "detached create");
            if (!(round & 1)) {
                const timespec idle{0, 2000000};
                nanosleep(&idle, nullptr);
                open_gate();
            }
            unsigned attempts = 0;
            while (__tunix_thread_storage(-1) != baseline && attempts++ < 1000) {
                const timespec pause{0, 1000000};
                nanosleep(&pause, nullptr);
            }
            check(__tunix_thread_storage(-1) == baseline, "autonomous detached reclamation");
        }
        check(!pthread_attr_destroy(&a), "detached attributes destroy");
        rlimit saved_limit;
        check(!getrlimit(RLIMIT_TUNIX_THREADS, &saved_limit), "read thread limit");
        const rlimit crowded_limit{96, saved_limit.rlim_max};
        check(!setrlimit(RLIMIT_TUNIX_THREADS, &crowded_limit), "bound admission test");
        gate = 0;
        pthread_t crowded[256];
        unsigned count = 0;
        int exhausted = 0;
        while (count < 256 &&
               !(exhausted = pthread_create(&crowded[count], nullptr, blocked, nullptr)))
            ++count;
        check(count && count < 256 && exhausted == EAGAIN, "thread admission exhaustion");
        open_gate();
        for (unsigned i = 0; i < count; ++i)
            check(!pthread_join(crowded[i], nullptr), "capacity recovery join");
        check(__tunix_thread_storage(-1) == baseline, "capacity recovery storage");
        check(!setrlimit(RLIMIT_TUNIX_THREADS, &saved_limit), "restore thread limit");
        // The initial thread exits while a child joins it, then that child exits.
        // The internal reaper must not prevent the parent from collecting us.
        check(!atexit(process_finalizer), "last thread finalizer registration");
        check(!pthread_create(&t, nullptr, exit_initial, reinterpret_cast<void*>(pthread_self())),
              "initial exit child");
        pthread_exit(reinterpret_cast<void*>(0xabcdef01));
    }
    int status;
    check(waitpid(process, &status, 0) == process && WIFEXITED(status) && WEXITSTATUS(status) == 17,
          "initial thread exit/process completion");
    const char message[] = "userspace: pthread lifecycle/TLS/reclamation passed\n";
    write(1, message, sizeof(message) - 1);
}

#endif

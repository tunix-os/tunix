// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/process_info.h>
#include <tunix/hardware_info.h>
#include <tunix/kernel_log.h>
#include <tunix/capability.h>
#include <poll.h>
#include <tunix/terminal_service.h>
#include <pthread.h>
#include <sched.h>
#include <tunix/ipc.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>
#include <tunix/usage.h>
#include <tunix/workload.h>
#if TUNIX_WORKLOAD_RUNTIME_TEST
#include <pty.h>
#include <sys/ioctl.h>
#include <tunix/login.h>
#endif
#include <tunix/cpu_clock.h>
#include <string.h>

namespace {
void print(const char* text) {
    write(1, text, strlen(text));
}

void check(bool ok, const char* what) {
    if (!ok) {
        print("userspace: FAILED accounting ");
        print(what);
        print("\n");
        _exit(255);
    }
}

// Publication is deliberately bounded. A busy remote CPU may invalidate an
// individual observation, so a test must retry rather than interpret it as zero.
tunix_process_info_v2 sample(pid_t pid = 0) {
    for (unsigned retry = 0; retry < 100; ++retry) {
        struct tunix_process_query_v2 query{};
        query.version = 2;
        query.bytes = sizeof(query);
        query.pid = pid ? pid : getpid();
        check(!tunix_process_query_v2(&query) && query.count == 1, "v2 query");
        auto& record = query.records[0];
        if (record.base.valid & TU_PROCESS_CPU_VALID)
            return record;
    }
    check(false, "publication progress");
    return {};
}

tunix_process_info_v3 metadata(pid_t pid = 0) {
    for (unsigned retry = 0; retry < 100; ++retry) {
        struct tunix_process_query_v3 query{};
        query.version = 3;
        query.bytes = sizeof(query);
        query.pid = pid ? pid : getpid();
        check(!tunix_process_query_v3(&query) && query.count == 1, "v3 query");
        if (query.records[0].base.base.valid & TU_PROCESS_NAME_VALID)
            return query.records[0];
    }
    check(false, "v3 image snapshot progress");
    return {};
}

void metadata_tests() {
    const auto own = metadata();
    check((own.base.base.valid & TU_PROCESS_RUN_STATE_VALID) &&
              own.run_state == TU_PROCESS_RUNNABLE,
          "current process runnable evidence");
    check((own.base.base.valid & TU_PROCESS_ARGS_VALID) && own.args[0] &&
              own.args[sizeof(own.args) - 1] == 0,
          "v3 own arguments");
    check(bool(own.terminal_id) == bool(own.base.base.has_terminal) &&
              (!own.terminal_id || !strcmp(own.terminal, "tty0")),
          "v3 terminal identity");
    check((own.base.base.valid & TU_PROCESS_NICE_VALID) && own.nice == 0,
          "neutral user scheduling policy");
    struct tunix_process_query_v3 malformed{};
    malformed.version = 3;
    malformed.bytes = sizeof(malformed) - 1;
    check(tunix_process_query_v3(&malformed) == -1 && errno == EINVAL, "v3 exact stride");
    malformed.bytes = sizeof(malformed);
    malformed.reserved[0] = 1;
    check(tunix_process_query_v3(&malformed) == -1 && errno == EINVAL, "v3 reserved fields");
    struct tunix_process_query legacy{};
    legacy.version = 1;
    legacy.bytes = sizeof(legacy);
    legacy.pid = getpid();
    check(!tunix_process_query(&legacy) && legacy.count == 1 &&
              legacy.records[0].incarnation == own.base.base.incarnation,
          "v1 metadata preserved");
    check(!tunix_process_query(&legacy) && !legacy.count,
          "PID selector respects an already consumed incarnation");
    const pid_t parent = getpid();
    const auto child = fork();
    check(child >= 0, "metadata fork");
    if (!child) {
        const auto inherited = metadata();
        check(!strcmp(inherited.args, own.args) && inherited.terminal_id == own.terminal_id &&
                  inherited.base.base.incarnation != own.base.base.incarnation,
              "fork metadata");
        check(!setuid(1234), "metadata unprivileged caller");
        const auto hidden = metadata(parent);
        check(!(hidden.base.base.valid & TU_PROCESS_ARGS_VALID) && !hidden.args[0],
              "foreign credential argument privacy");
        check(metadata().base.base.valid & TU_PROCESS_ARGS_VALID, "self argument access");
        _exit(0);
    }
    legacy.pid = child;
    legacy.after = 0;
    check(!tunix_process_query(&legacy) && !legacy.count,
          "PID selector excludes a child born after the snapshot");
    legacy.limit = 0;
    check(!tunix_process_query(&legacy) && legacy.count == 1 && legacy.records[0].pid == child &&
              legacy.records[0].ppid == parent,
          "fresh PID query observes the child until reaping");
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "metadata child status");
    legacy.after = 0;
    check(!tunix_process_query(&legacy) && !legacy.count, "reaped PID is absent");
    const auto exec_child = fork();
    check(exec_child >= 0, "metadata exec fork");
    if (!exec_child) {
        char long_argument[700];
        memset(long_argument, 'x', sizeof(long_argument) - 1);
        long_argument[sizeof(long_argument) - 1] = 0;
        char* args[] = {const_cast<char*>("child"), const_cast<char*>("metadata-args"),
                        long_argument, nullptr};
        char* env[] = {const_cast<char*>("SECRET=must-not-be-observed"), nullptr};
        execve("/bin/child", args, env);
        _exit(254);
    }
    check(waitpid(exec_child, &status, 0) == exec_child && WIFEXITED(status) &&
              !WEXITSTATUS(status),
          "exec argument truncation and snapshot");
    print("userspace: v3 process metadata and argument privacy passed\n");
}

void busy() {
    for (unsigned i = 0; i < 30000000; ++i)
        asm volatile("" ::: "memory");
}

void* worker(void* result) {
    busy();
    *static_cast<tunix_process_info_v2*>(result) = sample();
    return nullptr;
}

void sleep_interval() {
    const timespec delay{0, 100000000};
    check(!nanosleep(&delay, nullptr), "sleep");
}

void collect(pid_t pid) {
    int status = 0;
    const auto waited = waitpid(pid, &status, 0);
    if (waited != pid || !WIFEXITED(status) || WEXITSTATUS(status))
        dprintf(2, "accounting: child=%d waited=%d status=%x\n", pid, waited, status);
    check(waited == pid && WIFEXITED(status) && !WEXITSTATUS(status), "child status");
}
}

namespace {
tunix_usage usage(unsigned kind = TU_USAGE_PROCESS) {
    tunix_usage value{TU_USAGE_VERSION, sizeof(value), kind, 0, 0, 0, 0, 0, 0, 0};
    check(!tunix_usage_query(&value), "authoritative usage query");
    return value;
}

uint64_t ns(const timespec& value) {
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

uint64_t us(const timeval& value) {
    return uint64_t(value.tv_sec) * 1000000 + value.tv_usec;
}

tunix_process_info_v2 zombie_sample(pid_t pid) {
    for (unsigned retry = 0; retry < 100; ++retry) {
        auto result = sample(pid);
        if (result.base.state == TU_PROCESS_ZOMBIE)
            return result;
        sleep_interval();
    }
    check(false, "POSIX zombie deadline");
    return {};
}

struct Waiter {
    pid_t pid;
    int result = 0, error = 0;
};

void* competing_waiter(void* pointer) {
    auto& waiter = *static_cast<Waiter*>(pointer);
    int status;
    waiter.result = waitpid(waiter.pid, &status, 0);
    waiter.error = errno;
    return nullptr;
}

void* clock_worker(void*) {
    timespec thread_before{}, thread_after{}, process_after{};
    check(!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &thread_before), "worker CPU clock");
    busy();
    check(!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &thread_after) &&
              !clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &process_after),
          "worker clock sample");
    check(ns(thread_after) > ns(thread_before) && ns(process_after) >= ns(thread_after),
          "thread CPU clock measures actual worker");
    return nullptr;
}

struct ClockWorker {
    uint32_t stop = 0;
    tunix_clock_target identity{};
};

void* clock_target_worker(void* pointer) {
    auto& worker = *static_cast<ClockWorker*>(pointer);
    check(!tunix_syscall6(TU_CLOCK_REFERENCE, TU_CLOCK_IDENTITY, uintptr_t(&worker.identity), 0, 0,
                          0, 0),
          "worker clock identity");
    while (!__atomic_load_n(&worker.stop, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; i < 10000; ++i)
            asm volatile("" ::: "memory");
        tunix_syscall6(TU_YIELD, 0, 0, 0, 0, 0, 0);
    }
    return nullptr;
}

void* clock_exec_worker(void*) {
    char* args[] = {const_cast<char*>("child"), const_cast<char*>("clock-thread-rekey"), nullptr};
    char* env[] = {nullptr};
    execve("/bin/child", args, env);
    _exit(254);
}

void* park_clock_target(void* opaque) {
    const auto fd = int(uintptr_t(opaque));
    char unused;
    ssize_t result;
    do {
        result = read(fd, &unused, 1);
    } while (result < 0 && errno == EINTR);
    check(!result, "parked target wait reaches EOF");
    return nullptr;
}

void clock_reference_growth() {
    constexpr unsigned workers = 320;
    pthread_t threads[workers];
    clockid_t ids[workers];
    int park[2];
    check(!pipe(park), "parked clock target pipe");
    for (unsigned i = 0; i < workers; ++i) {
        check(!pthread_create(&threads[i], nullptr, park_clock_target,
                              reinterpret_cast<void*>(uintptr_t(park[0]))),
              "parked clock thread");
        check(!pthread_getcpuclockid(threads[i], &ids[i]) && (!i || ids[i] > ids[i - 1]),
              "simultaneous clock-reference growth");
    }
    timespec sample{};
    check(!clock_gettime(ids[workers - 1], &sample), "clock beyond the old table size");
    check(!close(park[1]), "release parked clock targets");
    for (auto thread : threads)
        check(!pthread_join(thread, nullptr), "collect parked clock target");
    check(!close(park[0]) && clock_gettime(ids[workers - 1], &sample) == -1 && errno == EINVAL,
          "retire the last clock identity");
    print("userspace: 320 simultaneous weak CPU clock references passed\n");
}

void clock_reference_tests() {
    clockid_t self, again;
    errno = EBUSY;
    check(!clock_getcpuclockid(0, &self) && errno == EBUSY, "self clock lookup direct error ABI");
    check(!clock_getcpuclockid(getpid(), &again) && self == again, "clock reference deduplication");
    check(clock_getcpuclockid(-1, &again) == EINVAL && errno == EBUSY, "clock negative PID");
    check(clock_getcpuclockid(0, nullptr) == EINVAL, "clock null result");
    timespec value{}, resolution{};
    check(!clock_gettime(self, &value) && !clock_getres(self, &resolution),
          "referenced process clock");
    clockid_t previous_clock = 0;
    tunix_clock_target previous_target{};
    for (unsigned round = 0; round < 12; ++round) {
        ClockWorker worker;
        pthread_t thread;
        check(!pthread_create(&thread, nullptr, clock_target_worker, &worker),
              "clock target create");
        clockid_t clock_id = -1;
        errno = EBUSY;
        check(!pthread_getcpuclockid(thread, &clock_id) && errno == EBUSY,
              "pthread clock captures startup generation");
        check(!pthread_getcpuclockid(thread, &again) && again == clock_id, "pthread clock dedup");
        if (previous_clock) {
            check(clock_gettime(previous_clock, &value) == -1 && errno == EINVAL,
                  "old thread clock never retargets after reuse");
            check(tunix_syscall6(TU_CLOCK_REFERENCE, TU_CLOCK_LOOKUP, uintptr_t(&previous_target),
                                 0, 0, 0, 0) == -TU_ESRCH,
                  "old native generation never aliases a new thread");
        }
        uint64_t last = 0;
        for (unsigned sample = 0; sample < 100; ++sample) {
            const auto error = clock_gettime(clock_id, &value);
            if (error || ns(value) < last)
                printf("clock-reference: error=%d errno=%d before=%llu after=%llu\n", error, errno,
                       (unsigned long long)last, (unsigned long long)ns(value));
            check(!error && ns(value) >= last, "remote thread clock monotonic during migration");
            last = ns(value);
        }
        __atomic_store_n(&worker.stop, 1u, __ATOMIC_RELEASE);
        check(!pthread_join(thread, nullptr), "clock target join");
        previous_clock = clock_id;
        previous_target = worker.identity;
        check(clock_gettime(clock_id, &value) == -1 && errno == EINVAL,
              "retired thread clock stale");
        check(clock_getres(clock_id, nullptr) == -1 && errno == EINVAL, "stale clock resolution");
        check(pthread_getcpuclockid(thread, &again) == ESRCH, "stale pthread clock lookup");
        check(tunix_syscall6(TU_CLOCK_REFERENCE, TU_CLOCK_LOOKUP, uintptr_t(&worker.identity), 0, 0,
                             0, 0) == -TU_ESRCH,
              "retired kernel thread generation stale");
    }
    for (unsigned round = 0; round < 4; ++round) {
        int gate[2];
        check(!pipe(gate), "clock child gate");
        auto child = fork();
        check(child >= 0, "clock child fork");
        if (!child) {
            close(gate[1]);
            check(!clock_gettime(self, &value), "fork inherits parent reference");
            char byte;
            check(read(gate[0], &byte, 1) == 1, "clock child release");
            _exit(0);
        }
        close(gate[0]);
        clockid_t child_clock{};
        check(!clock_getcpuclockid(child, &child_clock) && !clock_gettime(child_clock, &value),
              "live foreign process clock");
        check(write(gate[1], "x", 1) == 1, "release clock child");
        close(gate[1]);
        collect(child);
        check(clock_gettime(child_clock, &value) == -1 && errno == EINVAL,
              "dead process clock stale");
    }
    const auto confined = fork();
    check(confined >= 0, "clock confined fork");
    if (!confined) {
        check(!tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0), "clock capability entry");
        check(clock_gettime(self, &value) == -1 && errno == EPERM,
              "inherited clock loses authority");
        check(clock_getcpuclockid(getppid(), &again) == EPERM, "confined foreign clock lookup");
        check(!clock_getcpuclockid(0, &again) && !clock_gettime(again, &value),
              "confined own clock");
        _exit(0);
    }
    collect(confined);
    const auto unprivileged = fork();
    check(unprivileged >= 0, "clock credential fork");
    if (!unprivileged) {
        check(!setuid(1234), "clock drop credentials");
        check(clock_gettime(self, &value) == -1 && errno == EPERM,
              "read rechecks changed credentials");
        check(clock_getcpuclockid(getppid(), &again) == EPERM, "lookup permission denial");
        check(!clock_getcpuclockid(0, &again) && !clock_gettime(again, &value),
              "unprivileged own clock");
        _exit(0);
    }
    collect(unprivileged);
    const auto rekey = fork();
    check(rekey >= 0, "thread rekey fork");
    if (!rekey) {
        clockid_t leader;
        check(!pthread_getcpuclockid(pthread_self(), &leader), "original leader clock");
        int transfer[2];
        check(!pipe(transfer), "leader clock transfer");
        check(write(transfer[1], &leader, sizeof(leader)) == sizeof(leader), "save leader clock");
        check(dup2(transfer[0], 198) == 198, "leader clock inherited descriptor");
        close(transfer[0]);
        close(transfer[1]);
        pthread_t worker;
        check(!pthread_create(&worker, nullptr, clock_exec_worker, nullptr),
              "nonleader exec worker");
        for (;;)
            sleep_interval();
    }
    collect(rekey);
    print("userspace: process-bound CPU clock references passed\n");
}

void posix_accounting_tests() {
    clock_reference_tests();
    clock_reference_growth();
    auto invalid = usage();
    invalid.reserved = 1;
    check(tunix_usage_query(&invalid) == -1 && errno == EINVAL, "usage reserved validation");
    invalid = usage();
    invalid.version = 9;
    check(tunix_usage_query(&invalid) == -1 && errno == EINVAL, "usage version validation");
    invalid = usage();
    --invalid.bytes;
    check(tunix_usage_query(&invalid) == -1 && errno == EINVAL, "usage size validation");
    invalid = usage();
    invalid.kind = 2;
    check(tunix_usage_query(&invalid) == -1 && errno == EINVAL, "usage kind validation");
    check(tunix_usage_query(reinterpret_cast<tunix_usage*>(1)) == -1 && errno == EFAULT,
          "usage inaccessible pointer");
    check(tunix_syscall6(TU_USAGE_QUERY, uintptr_t(&invalid), 1, 0, 0, 0, 0) == -TU_EINVAL,
          "usage extra argument validation");
    check(sysconf(_SC_CLK_TCK) == 100 && CLOCKS_PER_SEC == 1000000, "POSIX clock units");
    check(sysconf(-1) == -1 && errno == EINVAL, "unknown sysconf selector");
    rusage resource{};
    check(getrusage(77, &resource) == -1 && errno == EINVAL, "rusage invalid selector");
    check(getrusage(RUSAGE_SELF, nullptr) == -1 && errno == EFAULT, "rusage null pointer");
    check(times(nullptr) == -1 && errno == EFAULT, "times null pointer");
    const clockid_t clocks[] = {CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_PROCESS_CPUTIME_ID,
                                CLOCK_THREAD_CPUTIME_ID};
    for (auto id : clocks) {
        timespec resolution{};
        check(!clock_getres(id, &resolution) && ns(resolution) > 0 &&
                  resolution.tv_nsec < 1000000000 && !clock_getres(id, nullptr),
              "clock resolution and optional output");
    }
    check(clock_getres(99, nullptr) == -1 && errno == EINVAL, "unknown resolution clock");
    check(clock_gettime(CLOCK_THREAD_CPUTIME_ID, reinterpret_cast<timespec*>(1)) == -1 &&
              errno == EFAULT,
          "CPU clock copyout fault");
    const auto before = usage();
    const auto clock_before = clock();
    timespec cpu_before{}, cpu_after{};
    check(!clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu_before), "process CPU clock");
    busy();
    for (unsigned i = 0; i < 3000; ++i)
        (void)getpid();
    check(!getrusage(RUSAGE_SELF, &resource), "rusage self");
    struct tms ticks{};
    const auto elapsed = times(&ticks);
    const auto clock_after = clock();
    check(!clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu_after), "process CPU clock after");
    const auto after = usage();
    check(after.user_ns > before.user_ns && after.kernel_ns > before.kernel_ns &&
              ns(cpu_after) > ns(cpu_before) && clock_after > clock_before,
          "POSIX user and kernel CPU accumulation");
    check(us(resource.ru_utime) >= before.user_ns / 1000 &&
              us(resource.ru_utime) <= after.user_ns / 1000 &&
              us(resource.ru_stime) >= before.kernel_ns / 1000 &&
              us(resource.ru_stime) <= after.kernel_ns / 1000,
          "normalized rusage conversion");
    check(ticks.tms_utime >= clock_t(before.user_ns / 10000000) &&
              ticks.tms_utime <= clock_t(after.user_ns / 10000000) &&
              elapsed >= clock_t(before.sampled_ns / 10000000) &&
              elapsed <= clock_t(after.sampled_ns / 10000000),
          "times CPU and boot origin");
    timespec thread_before{}, thread_after{};
    check(!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &thread_before), "caller thread clock");
    pthread_t thread;
    check(!pthread_create(&thread, nullptr, clock_worker, nullptr) &&
              !pthread_join(thread, nullptr),
          "CPU clock worker lifecycle");
    check(!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &thread_after), "caller clock after join");
    const auto thread_usage = usage(TU_USAGE_THREAD);
    check(thread_usage.user_ns + thread_usage.kernel_ns >= ns(thread_after) &&
              !thread_usage.children_user_ns && !thread_usage.children_kernel_ns,
          "current thread native totals");

    // Collect a child which has itself collected a busy descendant. Compare
    // exact native counters, not timing thresholds, across rollback and commit.
    int report[2];
    check(!pipe(report), "descendant report pipe");
    const auto children_before = usage();
    const auto child = fork();
    check(child >= 0, "POSIX accounting fork");
    if (!child) {
        close(report[0]);
        auto fresh = usage();
        check(!fresh.children_user_ns && !fresh.children_kernel_ns, "fork fresh child account");
        const auto grandchild = fork();
        check(grandchild >= 0, "accounting descendant fork");
        if (!grandchild) {
            busy();
            _exit(0);
        }
        collect(grandchild);
        busy();
        auto collected = usage();
        check(collected.children_user_ns > 0, "descendant CPU included");
        check(write(report[1], &collected, sizeof(collected)) == sizeof(collected),
              "descendant usage report");
        _exit(0);
    }
    close(report[1]);
    tunix_usage descendant;
    check(read(report[0], &descendant, sizeof(descendant)) == sizeof(descendant),
          "descendant report received");
    close(report[0]);
    const auto final = zombie_sample(child);
    auto observed = usage();
    check(observed.children_user_ns == children_before.children_user_ns &&
              observed.children_kernel_ns == children_before.children_kernel_ns,
          "observing zombie does not collect usage");
    check(waitpid(child, reinterpret_cast<int*>(1), 0) == -1 && errno == EFAULT,
          "wait copyout rollback");
    auto rollback = usage();
    check(rollback.children_user_ns == observed.children_user_ns &&
              rollback.children_kernel_ns == observed.children_kernel_ns,
          "failed wait leaves children account unchanged");
    collect(child);
    auto collected = usage();
    check(collected.children_user_ns - children_before.children_user_ns ==
                  final.user_ns + descendant.children_user_ns &&
              collected.children_kernel_ns - children_before.children_kernel_ns ==
                  final.kernel_ns + descendant.children_kernel_ns,
          "child and waited descendant transferred exactly once");
    check(!getrusage(RUSAGE_CHILDREN, &resource) &&
              us(resource.ru_utime) == collected.children_user_ns / 1000 &&
              us(resource.ru_stime) == collected.children_kernel_ns / 1000,
          "rusage children conversion");
    check(times(&ticks) >= 0 &&
              ticks.tms_cutime == clock_t(collected.children_user_ns / 10000000) &&
              ticks.tms_cstime == clock_t(collected.children_kernel_ns / 10000000),
          "times collected children conversion");
    check(waitpid(child, nullptr, WNOHANG) == -1 && errno == ECHILD, "no repeated child reap");
    auto repeated = usage();
    check(repeated.children_user_ns == collected.children_user_ns &&
              repeated.children_kernel_ns == collected.children_kernel_ns,
          "no duplicate charge");

    const auto race = fork();
    check(race >= 0, "competing wait fork");
    if (!race) {
        busy();
        _exit(0);
    }
    const auto race_final = zombie_sample(race);
    const auto race_before = usage();
    Waiter waiters[2]{{race}, {race}};
    pthread_t joins[2];
    for (unsigned i = 0; i < 2; ++i)
        check(!pthread_create(&joins[i], nullptr, competing_waiter, &waiters[i]), "create waiter");
    for (auto join : joins)
        check(!pthread_join(join, nullptr), "join waiter");
    check((waiters[0].result == race && waiters[1].result == -1 && waiters[1].error == ECHILD) ||
              (waiters[1].result == race && waiters[0].result == -1 && waiters[0].error == ECHILD),
          "one successful concurrent collector");
    const auto race_after = usage();
    check(race_after.children_user_ns - race_before.children_user_ns == race_final.user_ns &&
              race_after.children_kernel_ns - race_before.children_kernel_ns ==
                  race_final.kernel_ns,
          "concurrent waiters charge once");

    // Job-control reports are observable without collecting the child's account.
    const auto stopped = fork();
    check(stopped >= 0, "stopped child fork");
    if (!stopped) {
        check(!kill(getpid(), SIGSTOP), "self stop");
        busy();
        _exit(0);
    }
    const auto stop_before = usage();
    int stopped_status;
    check(waitpid(stopped, &stopped_status, WUNTRACED) == stopped && WIFSTOPPED(stopped_status),
          "wait for stopped child");
    check(waitpid(stopped, nullptr, WNOHANG) == 0, "nonblocking wait has no termination");
    const auto stop_after = usage();
    check(stop_before.children_user_ns == stop_after.children_user_ns &&
              stop_before.children_kernel_ns == stop_after.children_kernel_ns,
          "stop and WNOHANG do not collect CPU usage");
    check(!kill(stopped, SIGCONT), "continue stopped child");
    collect(stopped);

    // PID 1 adopts an uncollected grandchild. Only the adopting wait charges it;
    // the exiting intermediate parent contributes its own CPU time separately.
    int adopted_report[2], release[2];
    check(!pipe(adopted_report) && !pipe(release), "adoption pipes");
    const auto adopt_before = usage();
    const auto intermediate = fork();
    check(intermediate >= 0, "intermediate fork");
    if (!intermediate) {
        close(adopted_report[0]);
        close(release[1]);
        const auto adopted = fork();
        check(adopted >= 0, "adopted child fork");
        if (!adopted) {
            char byte;
            check(read(release[0], &byte, 1) == 1, "adopted release gate");
            busy();
            _exit(0);
        }
        check(write(adopted_report[1], &adopted, sizeof(adopted)) == sizeof(adopted),
              "report adopted identity");
        _exit(0);
    }
    close(adopted_report[1]);
    close(release[0]);
    pid_t adopted;
    check(read(adopted_report[0], &adopted, sizeof(adopted)) == sizeof(adopted),
          "read adopted identity");
    close(adopted_report[0]);
    const auto intermediate_final = zombie_sample(intermediate);
    collect(intermediate);
    const auto adopt_middle = usage();
    check(adopt_middle.children_user_ns - adopt_before.children_user_ns ==
                  intermediate_final.user_ns &&
              adopt_middle.children_kernel_ns - adopt_before.children_kernel_ns ==
                  intermediate_final.kernel_ns,
          "unwaited descendants excluded from original parent");
    check(write(release[1], "x", 1) == 1, "release adopted child");
    close(release[1]);
    const auto adopted_final = zombie_sample(adopted);
    check(adopted_final.base.ppid == getpid(), "adopted parent identity");
    collect(adopted);
    const auto adopt_after = usage();
    check(adopt_after.children_user_ns - adopt_middle.children_user_ns == adopted_final.user_ns &&
              adopt_after.children_kernel_ns - adopt_middle.children_kernel_ns ==
                  adopted_final.kernel_ns,
          "adopting parent collects usage exactly once");

    for (unsigned policy = 0; policy < 2; ++policy) {
        struct sigaction action{}, previous{};
        action.sa_handler = policy ? SIG_DFL : SIG_IGN;
        action.sa_flags = policy ? SA_NOCLDWAIT : 0;
        check(!sigaction(SIGCHLD, &action, &previous), "set automatic collection policy");
        const auto auto_before = usage();
        const auto discarded = fork();
        check(discarded >= 0, "automatic collection fork");
        if (!discarded) {
            busy();
            _exit(0);
        }
        int status;
        check(waitpid(discarded, &status, 0) == -1 && errno == ECHILD,
              "discarded child has no wait status");
        const auto auto_after = usage();
        check(auto_before.children_user_ns == auto_after.children_user_ns &&
                  auto_before.children_kernel_ns == auto_after.children_kernel_ns,
              "automatic collection discards usage");
        check(!sigaction(SIGCHLD, &previous, nullptr), "restore child disposition");
    }
    print("userspace: POSIX usage/clocks/child accounting passed\n");
}
}

namespace {
void kernel_log_tests() {
    check(tunix_log_open(~0u) == -1 && errno == EINVAL, "log flags");
    const int fd = tunix_log_open(0), comparison = tunix_log_open(0);
    check(fd >= 0 && comparison >= 0, "log snapshot open");
    check(fcntl(fd, F_GETFD) & FD_CLOEXEC, "log mandatory CLOEXEC");
    uint64_t rights;
    check(!tunix_fd_rights_get(fd, &rights) &&
              rights == (TU_RIGHT_READ | TU_RIGHT_POLL | TU_RIGHT_STAT | TU_RIGHT_SETFL),
          "log read-only authority");
    tunix_log_record first{}, same{};
    check(read(fd, &first, sizeof(first) - 1) == -1 && errno == EMSGSIZE, "log record boundary");
    check(read(fd, nullptr, sizeof(first)) == -1 && errno == EFAULT, "log failed copyout");
    check(read(fd, &first, sizeof(first)) == sizeof(first) &&
              read(comparison, &same, sizeof(same)) == sizeof(same) &&
              !memcmp(&first, &same, sizeof(first)),
          "log copyout preserves cursor");
    close(comparison);
    unsigned records = 1;
    bool early = first.flags & TU_LOG_EARLY;
    for (;;) {
        const auto n = read(fd, &same, sizeof(same));
        check(n >= 0, "log snapshot read");
        if (!n)
            break;
        check(n == sizeof(same) && same.version == TU_LOG_VERSION && same.bytes == sizeof(same) &&
                  same.text_bytes <= sizeof(same.text) &&
                  same.component_bytes <= sizeof(same.component),
              "log record layout");
        ++records;
        early |= same.flags & TU_LOG_EARLY;
    }
    check(early && records > 3, "early log retention");
    const auto child = fork();
    check(child >= 0, "log privilege fork");
    if (!child) {
        check(!setuid(1234), "log drop privilege");
        check(read(fd, &same, sizeof(same)) == -1 && errno == EPERM,
              "inherited log privilege recheck");
        check(tunix_log_open(0) == -1 && errno == EPERM, "unprivileged log open");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "log privilege child");
    close(fd);
    int descriptors[40];
    for (auto& descriptor : descriptors)
        check((descriptor = tunix_log_open(0)) >= 0, "independent log views beyond former ceiling");
    for (auto descriptor : descriptors)
        close(descriptor);
    const int follow = tunix_log_open(TU_LOG_FOLLOW | TU_LOG_NONBLOCK);
    check(follow >= 0, "log follow open");
    for (;;) {
        const auto n = read(follow, &same, sizeof(same));
        if (n == -1) {
            check(errno == EAGAIN, "log nonblocking follow");
            break;
        }
        check(n == sizeof(same), "log follow record");
    }
#if TUNIX_LOG_TEST
    pollfd pending{follow, POLLIN, 0};
    check(poll(&pending, 1, 2000) == 1 && (pending.revents & POLLIN),
          "log worker poll notification");
    bool probe = false;
    for (unsigned i = 0; i < 8192; ++i) {
        const auto n = read(follow, &same, sizeof(same));
        if (n < 0) {
            check(errno == EAGAIN, "log follow drain");
            break;
        }
        check(n == sizeof(same), "log probe read");
        probe |= same.component_bytes == 8 && !memcmp(same.component, "log-test", 8);
    }
    check(probe, "log retained worker probe");
#endif
    close(follow);
    print("userspace: kernel log snapshot, permissions, copyout, quotas and follow passed\n");
}

void hardware_observation_tests() {
    for (unsigned kind = TU_HARDWARE_CPU; kind <= TU_HARDWARE_BLOCK_DETAIL; ++kind) {
        struct tunix_hardware_query query{};
        query.version = 1;
        query.bytes = sizeof(query);
        query.kind = kind;
        unsigned seen = 0;
        do {
            check(!tunix_hardware_query(&query), "hardware query");
            check(query.generation && query.count <= TU_HARDWARE_BATCH &&
                      (kind >= TU_HARDWARE_BLOCK
                           ? query.cursor >= seen + query.count
                           : query.generation == 1 && query.cursor == seen + query.count),
                  "hardware continuation");
            for (unsigned i = 0; i < query.count; ++i) {
                if (kind == TU_HARDWARE_CPU) {
                    const auto& cpu = query.records.cpus[i];
                    check(cpu.cpu == seen + i && cpu.vendor[0] &&
                              (cpu.siblings & (1ull << cpu.cpu)) && (cpu.enabled & TU_ENABLED_CET),
                          "CPU publication");
                } else if (kind == TU_HARDWARE_CPU_DETAIL) {
                    const auto& cpu = query.records.cpu_details[i];
                    check(cpu.cpu == seen + i && (cpu.valid & TU_CPU_BRAND_KNOWN) &&
                              (cpu.advertised & TU_DETAIL_SHSTK) && (cpu.xstate_enabled & 3) == 3,
                          "CPU detail publication");
                } else if (kind == TU_HARDWARE_PCI_DETAIL) {
                    const auto& pci = query.records.pci_details[i];
                    check(pci.identity == seen + i + 1 && !(pci.capabilities & pci.ambiguous),
                          "PCI detail publication");
                } else if (kind == TU_HARDWARE_BLOCK) {
                    const auto& disk = query.records.blocks[i];
                    check(disk.identity == seen + i + 1 && disk.sectors && disk.sector_bytes,
                          "block geometry publication");
                } else if (kind == TU_HARDWARE_BLOCK_DETAIL) {
                    check(query.records.block_details[i].identity == seen + i + 1,
                          "block detail identity");
                } else if (kind == TU_HARDWARE_BLOCK_MEDIA) {
                    check(query.records.media[i].identity == seen + i + 1, "block medium identity");
                } else if (kind == TU_HARDWARE_PARTITION) {
                    const auto& p = query.records.partitions[i];
                    check(p.identity && p.disk && p.lease && p.number && p.sectors &&
                              p.sector_bytes,
                          "partition publication");
                } else if (kind == TU_HARDWARE_USB) {
                    const auto& usb = query.records.usb[i];
                    check(usb.identity && usb.root_port && usb.slot && usb.speed_kbps,
                          "USB descriptor publication");
                } else {
                    const auto& pci = query.records.pci[i];
                    check(pci.identity == seen + i + 1 && pci.slot < 32 && pci.function < 8 &&
                              pci.vendor != 0xffff,
                          "PCI publication");
                }
            }
            seen += query.count;
        } while (query.count);
        check(seen == query.total && (kind != TU_HARDWARE_CPU || seen), "hardware total");
        query.cursor = UINT64_MAX;
        check(tunix_hardware_query(&query) == -1 && errno == EINVAL, "hardware cursor bounds");
        query.cursor = 0;
        query.generation = UINT64_MAX;
        check(tunix_hardware_query(&query) == -1 &&
                  errno == (kind >= TU_HARDWARE_BLOCK ? EAGAIN : EINVAL),
              "hardware generation");
        query.generation = 0;
        query.reserved[0] = 1;
        check(tunix_hardware_query(&query) == -1 && errno == EINVAL, "hardware reserved");
        query.reserved[0] = 0;
        --query.bytes;
        check(tunix_hardware_query(&query) == -1 && errno == EINVAL, "hardware exact size");
    }
    print("userspace: CPU/PCI/block/USB observation queries passed\n");
}

struct tunix_workload_sample sample_workload(pid_t pid) {
    struct tunix_workload_sample row{};
    row.version = TUNIX_WORKLOAD_VERSION;
    row.size = sizeof(row);
    row.pid = pid;
    check(!tunix_workload_sample(&row), "workload observation");
    return row;
}

#if TUNIX_WORKLOAD_RUNTIME_TEST
struct FairRun {
    uint64_t start_ns, stop_ns;
    uint32_t go;

    struct Sample {
        uint64_t cpu_ns, iterations;
    } samples[33];
};

struct FairWorker {
    FairRun* run;
    unsigned index;
    int ready;
};

uint64_t nanoseconds(clockid_t clock) {
    timespec now;
    check(!clock_gettime(clock, &now), "workload benchmark clock");
    return uint64_t(now.tv_sec) * 1000000000 + uint64_t(now.tv_nsec);
}

void* fair_worker(void* context) {
    const auto& worker = *static_cast<FairWorker*>(context);
    auto& run = *worker.run;
    check(write(worker.ready, "r", 1) == 1, "fair worker ready");
    while (!__atomic_load_n(&run.go, __ATOMIC_ACQUIRE))
        futex(&run.go, TU_FUTEX_WAIT, 0, nullptr);
    while (nanoseconds(CLOCK_MONOTONIC) < run.start_ns)
        __asm__ volatile("pause");
    const auto before = nanoseconds(CLOCK_THREAD_CPUTIME_ID);
    uint64_t iterations = 0;
    while (nanoseconds(CLOCK_MONOTONIC) < run.stop_ns) {
        for (unsigned step = 0; step < 256; ++step) {
            __asm__ volatile("" : "+r"(iterations));
            ++iterations;
        }
    }
    run.samples[worker.index] = {nanoseconds(CLOCK_THREAD_CPUTIME_ID) - before, iterations};
    return nullptr;
}

void fairness_run(unsigned build_workers, bool distinct_users = false) {
    const int object = tunix_shm_create(4096, O_CLOEXEC);
    check(object >= 0, "fair fixture backing");
    auto* run =
        static_cast<FairRun*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
    check(run != MAP_FAILED && !close(object), "fair fixture mapping");
    int ready[2];
    check(!pipe(ready), "fair fixture readiness");
    pid_t children[2]{};
    const unsigned groups = build_workers ? 2 : 1;
    for (unsigned group = 0; group < groups; ++group) {
        children[group] = fork();
        check(children[group] >= 0, "fair fixture process");
        if (!children[group]) {
            int master = -1, slave = -1;
            if (distinct_users) {
                check(setsid() == getpid() &&
                          !openpty(&master, &slave, nullptr, nullptr, nullptr) &&
                          !ioctl(slave, TU_TIOCSCTTY, 0),
                      "fair fixture login PTY");
                struct tunix_login_identity identity{};
                identity.version = TUNIX_LOGIN_VERSION;
                identity.size = sizeof(identity);
                identity.uid = 1000 + group;
                strcpy(identity.name, group ? "build" : "editor");
                check(!tunix_login_control(TU_LOGIN_SET, &identity) && !setuid(identity.uid),
                      "fair fixture establish distinct login UIDs");
            }
            check(!tunix_workload_enter_app(), "fair fixture application identity");
            cpu_set_t cpus{};
            CPU_SET(1, &cpus);
            check(!pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus),
                  "fair fixture single guest CPU");
            const unsigned count = group ? build_workers : 1;
            pthread_t threads[32];
            FairWorker workers[32];
            for (unsigned i = 0; i < count; ++i) {
                workers[i] = {run, group + i, ready[1]};
                check(!pthread_create(&threads[i], nullptr, fair_worker, &workers[i]),
                      "fair fixture create worker");
            }
            for (unsigned i = 0; i < count; ++i)
                check(!pthread_join(threads[i], nullptr), "fair fixture join");
            if (distinct_users)
                check(!close(slave) && !close(master), "fair fixture close login PTY");
            _exit(0);
        }
    }

    for (unsigned i = 0; i <= build_workers; ++i) {
        char mark;
        check(read(ready[0], &mark, 1) == 1 && mark == 'r', "fair fixture ready gate");
    }
    run->start_ns = nanoseconds(CLOCK_MONOTONIC) + 150000000;
    run->stop_ns = run->start_ns + 1000000000;
    __atomic_store_n(&run->go, 1u, __ATOMIC_RELEASE);
    check(futex(&run->go, TU_FUTEX_WAKE, 33, nullptr) >= 0, "fair fixture release");
    for (unsigned group = 0; group < groups; ++group) {
        int status;
        check(waitpid(children[group], &status, 0) == children[group] && WIFEXITED(status) &&
                  !WEXITSTATUS(status),
              "fair fixture collect");
    }
    uint64_t build = 0, least = UINT64_MAX;
    for (unsigned i = 1; i <= build_workers; ++i) {
        build += run->samples[i].cpu_ns;
        if (run->samples[i].cpu_ns < least)
            least = run->samples[i].cpu_ns;
    }
    const auto editor = run->samples[0];
    char report[160];
    snprintf(report, sizeof(report),
             "P7LIVE %sworkers=%u editor_ns=%llu build_ns=%llu least_ns=%llu editor_iter=%llu\n",
             distinct_users ? "cross-uid " : "", build_workers, (unsigned long long)editor.cpu_ns,
             (unsigned long long)build, (unsigned long long)(build_workers ? least : 0),
             (unsigned long long)editor.iterations);
    print(report);
    check(editor.cpu_ns && (!build_workers || least), "fair fixture forward progress");
#if TUNIX_WORKLOAD_RUNTIME_TEST == 2
    if (build_workers) {
        const auto total = editor.cpu_ns + build;
        check(editor.cpu_ns * 100 > total * 42 && editor.cpu_ns * 100 < total * 58 &&
                  least * build_workers * 4 > build * 3,
              "live application shares");
    }
#endif
    check(!close(ready[0]) && !close(ready[1]) && !munmap(run, 4096), "fair fixture cleanup");
}
#endif

uint64_t budget_time(clockid_t id) {
    timespec time{};
    check(!clock_gettime(id, &time), "application budget clock");
    return ns(time);
}

struct tunix_workload_resources application_sample(pid_t pid = 0) {
    struct tunix_workload_resources row{};
    row.version = TUNIX_WORKLOAD_VERSION;
    row.size = sizeof(row);
    row.pid = pid;
    check(!tunix_workload_resources(&row), "application resource accounting");
    return row;
}

void resource_tests() {
    struct Result {
        uint64_t elapsed, cpu, throttles;
        unsigned busy;
    };

    auto* report = static_cast<Result*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    check(report != MAP_FAILED, "application statistics page");
    int gate[2];
    check(!pipe(gate), "user spin gate");
    const auto root = fork();
    check(root >= 0, "budget application fork");
    if (!root) {
        tunix_workload_limits config{};
        config.version = TUNIX_WORKLOAD_VERSION;
        config.size = sizeof(config);
        config.cpu_period_us = 20000;
        config.cpu_quota_us = 999;
        check(tunix_workload_enter_limited(&config) < 0 && errno == EINVAL, "quota validation");
        config.cpu_quota_us = 4000;
        config.tasks_max = 2;
        check(!tunix_workload_enter_limited(&config), "application budget admission");
        auto row = application_sample();
        check(row.tasks == 1 && row.limits.cpu_weight == 100 &&
                  row.identity == sample_workload(0).identity,
              "initial task charge");
        check(!close(gate[0]) && write(gate[1], "1", 1) == 1 && !close(gate[1]),
              "notify spin parent");
        // No system calls or hints. The tickless CPU deadline must suffice.
        while (!__atomic_load_n(&report->busy, __ATOMIC_ACQUIRE))
            asm volatile("" ::: "memory");
        check(application_sample().throttles, "pure userspace spin is limited");
        const auto started = budget_time(CLOCK_MONOTONIC);
        const auto initial = application_sample().cpu_ns;
        const auto sibling = fork();
        check(sibling >= 0, "admit last budgeted child");
        if (!sibling) {
            check(!setpgid(0, 0) && application_sample().identity == row.identity,
                  "job cannot escape app accounting");
            check(tunix_workload_enter_app() == -1 && errno == EPERM, "no funding escape");
            check(fork() < 0 && errno == EAGAIN, "task ceiling");
        }
        const auto end = budget_time(CLOCK_THREAD_CPUTIME_ID) + 12000000;
        do {
            for (unsigned j = 0; j < 5000; ++j)
                asm volatile("" ::: "memory");
        } while (budget_time(CLOCK_THREAD_CPUTIME_ID) < end);
        if (!sibling)
            _exit(0);
        int status;
        check(waitpid(sibling, &status, 0) == sibling && !status, "collect budgeted job");
        row = application_sample();
        const auto elapsed = budget_time(CLOCK_MONOTONIC) - started;
        report->elapsed = elapsed;
        report->cpu = row.cpu_ns - initial;
        report->throttles = row.throttles;
        check(row.tasks == 1 && row.tasks_denied == 1 && row.throttles && row.throttled_ns &&
                  row.cpu_ns >= 20000000 && elapsed >= 80000000,
              "cross-process CPU ceiling and retirement");
        row.identity++;
        check(tunix_workload_resources(&row) == -1 && errno == ESTALE, "stale budget selector");
        _exit(0);
    }
    char ready;
    check(!close(gate[1]) && read(gate[0], &ready, 1) == 1 && !close(gate[0]), "spin ready");
    usleep(80000);
    __atomic_store_n(&report->busy, 1u, __ATOMIC_RELEASE);
    int status;
    check(waitpid(root, &status, 0) == root && !status, "application budget test");
    char line[144];
    snprintf(line, sizeof(line),
             "userspace: workload quota 1/5 elapsed=%llu cpu=%llu throttles=%llu\n",
             (unsigned long long)report->elapsed, (unsigned long long)report->cpu,
             (unsigned long long)report->throttles);
    print(line);
    check(!munmap(report, 4096), "release application statistics");
}

void workload_tests() {
    resource_tests();
    const auto base = sample_workload(0);
    check(base.kind == TU_WORKLOAD_SYSTEM, "initial system workload");
    int gate[2], ready[2], start_workers[2];
    check(!pipe(gate) && !pipe(ready) && !pipe(start_workers), "workload fixture pipes");
    constexpr unsigned workers = 24; // Exercises more than one observation page.
    pid_t children[workers]{};
    for (unsigned i = 0; i < workers; ++i) {
        children[i] = fork();
        check(children[i] >= 0, "workload fork");
        if (!children[i]) {
            close(gate[1]);
            close(ready[0]);
            close(start_workers[1]);
            char start_byte;
            check(read(start_workers[0], &start_byte, 1) == 1, "workload start gate");
            close(start_workers[0]);
            timespec start{}, now{};
            check(!clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &start), "workload CPU start");
            do {
                check(!clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &now), "workload CPU sample");
            } while (ns(now) - ns(start) < 1000000);
            check(write(ready[1], "r", 1) == 1, "workload worker ready");
            char release;
            check(read(gate[0], &release, 1) == 1, "workload retirement gate");
            _exit(0);
        }
        check(!setpgid(children[i], children[0]), "shell pipeline shares a POSIX job");
    }
    close(gate[0]);
    close(ready[1]);
    close(start_workers[0]);
    char signals[workers]{};
    check(write(start_workers[1], signals, workers) == workers, "start CPU workers");
    close(start_workers[1]);
    for (unsigned i = 0; i < workers; ++i) {
        char mark;
        check(read(ready[0], &mark, 1) == 1 && mark == 'r', "workload worker prepared");
    }
    for (auto child : children) {
        const auto row = sample_workload(child);
        check(row.kind == TU_WORKLOAD_JOB && row.identity && row.parent == base.identity &&
                  row.members == workers && row.more,
              "one accounted workload across pipeline members");
    }
    auto first = sample_workload(children[1]);
    auto tail = first;
    check(!tunix_workload_sample(&tail) && !tail.more && tail.after > first.after &&
              first.user_ns + first.kernel_ns + tail.user_ns + tail.kernel_ns > 0,
          "live CPU time across observation pages");
    const auto leader = children[0];
    check(!kill(leader, SIGKILL), "retire the workload's job leader");
    int status;
    check(waitpid(leader, &status, 0) == leader && WIFSIGNALED(status), "collect job leader");
    check(tunix_workload_sample(&first) == -1 && errno == EAGAIN,
          "membership change invalidates partial CPU totals");
    auto reduced = sample_workload(children[1]);
    check(reduced.members == workers - 1 && reduced.identity == tail.identity,
          "workload survives the job leader's exit");
    const auto running = first.user_ns + first.kernel_ns + tail.user_ns + tail.kernel_ns;
    auto cumulative = reduced.user_ns + reduced.kernel_ns;
    check(!tunix_workload_sample(&reduced) && !reduced.more &&
              cumulative + reduced.user_ns + reduced.kernel_ns >= running,
          "departed CPU time retained");
    check(write(gate[1], signals, workers - 1) == workers - 1, "release entire workload");
    close(gate[1]);
    close(ready[0]);
    for (unsigned i = 1; i < workers; ++i)
        check(waitpid(children[i], &status, 0) == children[i] && WIFEXITED(status) &&
                  !WEXITSTATUS(status),
              "release job member");

    const auto application = fork();
    check(application >= 0, "launch application fork");
    if (!application) {
        check(!tunix_workload_enter_app(), "application workload admission");
        check(tunix_workload_enter_app() == -1 && errno == EALREADY, "one launch per process");
        const auto app = sample_workload(0);
        check(app.kind == TU_WORKLOAD_APP && app.identity != tail.identity &&
                  app.parent == base.identity,
              "distinct application identity");
        const auto child = fork();
        check(child >= 0, "application worker fork");
        if (!child) {
            check(sample_workload(0).identity == app.identity, "fork retains application workload");
            char path[] = "/bin/child", mode[] = "workload-identity", identity[24]{};
            snprintf(identity, sizeof(identity), "%llu", (unsigned long long)app.identity);
            char* arguments[]{path, mode, identity, nullptr};
            execve(path, arguments, nullptr);
            _exit(97);
        }
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
              "exec retains workload identity");
        _exit(0);
    }
    check(waitpid(application, &status, 0) == application && WIFEXITED(status) &&
              !WEXITSTATUS(status),
          "collect application workload");
    const auto confined = fork();
    check(confined >= 0, "workload confinement fork");
    if (!confined) {
        struct tunix_workload_sample row{};
        row.version = TUNIX_WORKLOAD_VERSION;
        row.size = sizeof(row);
        check(!tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0), "enter workload confinement");
        check(tunix_workload_sample(&row) == -1 && errno == EPERM,
              "confined readers cannot sample peers through their group");
        check(tunix_workload_enter_app() == -1 && errno == EPERM, "confined workload launch");
        _exit(0);
    }
    check(waitpid(confined, &status, 0) == confined && WIFEXITED(status) && !WEXITSTATUS(status),
          "collect confined workload fixture");
    print("userspace: scoped workload groups, CPU samples and fork/exec passed\n");
}

}

extern "C" const unsigned char __executable_start[], etext[];

extern "C" void workload_runtime_tests() {
    // The distinct-UID case creates two PTYs using the live terminal service.
#if TUNIX_WORKLOAD_RUNTIME_TEST
    constexpr unsigned worker_counts[]{0, 1, 8, 32};
    for (const unsigned workers : worker_counts)
        fairness_run(workers);
    fairness_run(32, true);
    print("P7LIVE workload runtime passed\n");
#endif
}

extern "C" void process_accounting_tests() {
    workload_tests();
    tunix_system_info_v4 machine{};
    machine.version = 4;
    machine.bytes = sizeof(machine);
    check(!tunix_system_query_v4(&machine), "CPU inventory");
    if (machine.online_cpus > 64) {
        const auto bytes = CPU_ALLOC_SIZE(machine.online_cpus);
        auto* saved = CPU_ALLOC(machine.online_cpus);
        auto* selected = CPU_ALLOC(machine.online_cpus);
        check(saved && selected && !pthread_getaffinity_np(pthread_self(), bytes, saved),
              "wide affinity snapshot");
        CPU_SET_S(64, bytes, selected);
        check(!pthread_setaffinity_np(pthread_self(), bytes, selected), "select CPU 64");
        timespec start{}, now{};
        check(!clock_gettime(CLOCK_MONOTONIC, &start), "wide affinity start");
        unsigned cpu;
        do {
            check(!clock_gettime(CLOCK_MONOTONIC, &now) && ns(now) - ns(start) < 10000000000ull,
                  "wide affinity handoff timed out");
            sched_yield();
            unsigned lo, hi;
            asm volatile("rdtscp; lfence" : "=a"(lo), "=d"(hi), "=c"(cpu) : : "memory");
        } while (cpu != 64);
        check(!pthread_setaffinity_np(pthread_self(), bytes, saved), "restore wide affinity");
        CPU_FREE(selected);
        CPU_FREE(saved);
        print("userspace: execution on CPU 64 verified\n");
    }

    // Exact RSS deltas below describe data mappings. A fork-only branch can
    // straddle a demand-paged text boundary after an unrelated link-layout
    // change. Make code resident before sampling, rather than weakening the
    // COW/PROT_NONE/unmap assertions to tolerate unexplained resident pages.
    for (auto address = uintptr_t(__executable_start); address < uintptr_t(etext); address += 4096)
        (void)*reinterpret_cast<const volatile unsigned char*>(address);

    kernel_log_tests();
    hardware_observation_tests();
    posix_accounting_tests();
    metadata_tests();
    tunix_terminal_message forbidden_cells{};
    check(tunix_terminal_service(TU_TERMINAL_CELLS, &forbidden_cells) == -1 && errno == EPERM,
          "ordinary process cannot render cells");
    auto before = sample();
    busy();
    auto active = sample();
    check(active.user_ns > before.user_ns && active.kernel_ns >= before.kernel_ns,
          "userspace attribution");
    for (unsigned i = 0; i < 5000; ++i)
        (void)getpid();
    auto kernel = sample();
    check(kernel.kernel_ns > active.kernel_ns, "syscall attribution");
    sleep_interval();
    auto sleeping = sample();
    const auto wall = sleeping.base.sampled_ns - kernel.base.sampled_ns;
    const auto cpu = sleeping.user_ns - kernel.user_ns + sleeping.kernel_ns - kernel.kernel_ns;
    check(cpu < wall / 2, "sleep excluded from CPU time");

    tunix_process_info_v2 worker_times[2];
    pthread_t threads[2];
    for (unsigned i = 0; i < 2; ++i)
        check(!pthread_create(&threads[i], nullptr, worker, &worker_times[i]), "create worker");
    for (auto thread : threads)
        check(!pthread_join(thread, nullptr), "join worker");
    auto joined = sample();
    for (const auto& observed : worker_times)
        check(joined.user_ns >= observed.user_ns && joined.kernel_ns >= observed.kernel_ns,
              "exited thread totals retained");

    struct tunix_system_info_v2 system{};
    tunix_system_info_v4 scalable{};
    scalable.version = 4;
    scalable.bytes = sizeof(scalable);
    check(!tunix_system_query_v4(&scalable) && !scalable.count && scalable.online_cpus &&
              scalable.page_bytes == 4096,
          "system v4 sizing");
    system.base.version = 2;
    system.base.bytes = sizeof(system);
    if (scalable.online_cpus <= TU_SYSTEM_INFO_CPUS)
        check(!tunix_system_query_v2(&system) && scalable.online_cpus == system.base.online_cpus,
              "system v2");
    else
        check(tunix_system_query_v2(&system) == -1 && errno == EOVERFLOW, "legacy CPU capacity");
    bool valid = false;
    uint64_t user = 0, irq = 0, idle = 0;
    tunix_cpu_sample chunk[16];
    for (unsigned retry = 0; retry < 100 && !valid; ++retry) {
        valid = true;
        user = irq = idle = 0;
        scalable.capacity = 16;
        scalable.rows = uintptr_t(chunk);
        scalable.first_cpu = 0;
        while (scalable.first_cpu < scalable.online_cpus) {
            check(!tunix_system_query_v4(&scalable) && scalable.count, "system CPU accounting");
            for (unsigned i = 0; i < scalable.count; ++i) {
                valid &= (chunk[i].info.valid & TU_CPU_MODES_VALID) != 0;
                user += chunk[i].times.user_ns;
                irq += chunk[i].times.irq_ns;
                idle += chunk[i].times.idle_ns;
            }
            scalable.first_cpu += scalable.count;
        }
    }
    check(valid && user && irq && idle, "system attribution");
    tunix_cpu_sample row{};
    scalable.capacity = 1;
    scalable.rows = uintptr_t(&row);
    for (unsigned i = 0; i < scalable.online_cpus; ++i) {
        scalable.first_cpu = i;
        check(!tunix_system_query_v4(&scalable) && scalable.count == 1 && row.info.cpu == i,
              "system v4 CPU window");
    }
    scalable.first_cpu = scalable.online_cpus;
    check(!tunix_system_query_v4(&scalable) && !scalable.count, "system v4 end");
    scalable.first_cpu = 0;
    scalable.rows = UINTPTR_MAX;
    check(tunix_system_query_v4(&scalable) == -1 && errno == EFAULT, "system v4 buffer wrap");
    system.base.bytes = sizeof(system.base);
    check(tunix_system_query_v2(&system) == -1 && errno == EINVAL, "v2 size rejection");
    check(tunix_syscall6(TU_PROCESS_QUERY, 1, 0, 0, 0, 0, 0) == -EFAULT, "bad pointer");

    // Isolate VM measurements from pthread stack-cache activity. Repeated
    // samples prefault the observer's own output/stack before measuring mappings.
    const auto child = fork();
    check(child >= 0, "memory fork");
    if (!child) {
        for (unsigned i = 0; i < 3; ++i)
            (void)sample();
        constexpr size_t bytes = 64 * 4096;
        auto* memory = static_cast<volatile char*>(
            mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
        check(memory != MAP_FAILED, "lazy reservation");
        const auto lazy = sample();
        for (size_t i = 0; i < bytes; i += 4096)
            memory[i] = 1;
        const auto resident = sample();
        check((resident.base.valid & TU_PROCESS_RSS_VALID) &&
                  resident.resident_bytes >= lazy.resident_bytes + bytes,
              "faulted RAM counted");
        check(!mprotect(const_cast<char*>(memory), bytes, PROT_NONE), "protect none");
        const auto protected_memory = sample();
        check(protected_memory.resident_bytes == resident.resident_bytes,
              "PROT_NONE retains resident RAM");
        check(!mprotect(const_cast<char*>(memory), bytes, PROT_READ | PROT_WRITE),
              "restore access");
        const auto cow = fork();
        check(cow >= 0, "COW fork");
        if (!cow) {
            auto inherited = sample();
            for (size_t i = 0; i < bytes; i += 4096)
                memory[i] = 2;
            auto copied = sample();
            check(copied.resident_bytes == inherited.resident_bytes, "COW preserves RSS");
            _exit(0);
        }
        collect(cow);
        check(memory[0] == 1, "COW isolation");
        const auto mapped = sample();
        check(!munmap(const_cast<char*>(memory), bytes), "unmap");
        auto unmapped = sample();
        check(unmapped.resident_bytes + bytes == mapped.resident_bytes &&
                  unmapped.base.virtual_bytes + bytes == mapped.base.virtual_bytes,
              "unmap releases resident and virtual bytes");
        const int object = tunix_shm_create(8192, O_CLOEXEC);
        check(object >= 0, "shared backing");
        auto* first = static_cast<volatile char*>(
            mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        auto* second = static_cast<volatile char*>(
            mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        check(first != MAP_FAILED && second != MAP_FAILED, "shared aliases");
        const auto reserved = sample();
        first[0] = 3;
        first[4096] = 4;
        check(second[0] == 3 && second[4096] == 4, "shared contents");
        const auto aliased = sample();
        check(aliased.resident_bytes == reserved.resident_bytes + 4 * 4096,
              "RSS counts each shared resident mapping");
        check(!munmap(const_cast<char*>(first), 8192) && !munmap(const_cast<char*>(second), 8192),
              "shared unmap");
        close(object);
        const auto released = sample();
        check(released.resident_bytes + 4 * 4096 == aliased.resident_bytes, "shared RSS release");

        check(!tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0), "capability entry");
        check(tunix_log_open(0) == -1 && errno == EPERM, "confined ambient log open");
        struct tunix_hardware_query hardware{};
        hardware.version = 1;
        hardware.bytes = sizeof(hardware);
        hardware.kind = TU_HARDWARE_CPU;
        check(tunix_hardware_query(&hardware) == -1 && errno == EPERM, "hardware confined query");
        check(sample().base.pid == getpid(), "v2 confined self");
        (void)usage();
        (void)usage(TU_USAGE_THREAD);
        struct tunix_process_query_v2 forbidden{};
        forbidden.version = 2;
        forbidden.bytes = sizeof(forbidden);
        check(tunix_process_query_v2(&forbidden) == -1 && errno == EPERM,
              "v2 confined enumeration");
        _exit(0);
    }
    // Observe finalized usage before collection; querying must not reap it.
    tunix_process_info_v2 zombie;
    for (unsigned retry = 0;; ++retry) {
        zombie = sample(child);
        if (zombie.base.state == TU_PROCESS_ZOMBIE)
            break;
        check(retry < 100, "zombie deadline");
        sleep_interval();
    }
    check(zombie.user_ns && zombie.kernel_ns, "zombie retains CPU usage");
    auto final = sample(child);
    check(final.user_ns == zombie.user_ns && final.kernel_ns == zombie.kernel_ns,
          "zombie counters frozen");
    collect(child);

    const auto exec_child = fork();
    check(exec_child >= 0, "exec fork");
    if (!exec_child) {
        busy();
        auto saved = sample();
        int channel[2];
        check(!pipe(channel), "exec observation pipe");
        check(write(channel[1], &saved, sizeof(saved)) == sizeof(saved), "save exec counters");
        clockid_t saved_clock;
        check(!clock_getcpuclockid(0, &saved_clock), "create exec-persistent clock");
        check(write(channel[1], &saved_clock, sizeof(saved_clock)) == sizeof(saved_clock),
              "save exec clock reference");
        check(dup2(channel[0], 197) == 197, "exec inherited descriptor");
        close(channel[0]);
        close(channel[1]);
        char* arguments[] = {const_cast<char*>("child"), const_cast<char*>("accounting"), nullptr};
        char* environment[] = {nullptr};
        execve("/bin/child", arguments, environment);
        _exit(254);
    }
    collect(exec_child);
    for (unsigned command = 0; command < 17; ++command) {
        int output[2];
        check(!pipe(output), "utility output pipe");
        const auto tool = fork();
        check(tool >= 0, "utility fork");
        if (!tool) {
            close(output[0]);
            check(dup2(output[1], 1) == 1, "utility stdout");
            close(output[1]);
            char* ps[] = {const_cast<char*>("ps"), const_cast<char*>("-A"), nullptr};
            char* top[] = {const_cast<char*>("top"), const_cast<char*>("-b"),
                           const_cast<char*>("-n"), const_cast<char*>("2"), nullptr};
            char* bad[] = {const_cast<char*>("top"), const_cast<char*>("-n"),
                           const_cast<char*>("0"), nullptr};
            char* env[] = {nullptr};
            char id[24];
            snprintf(id, sizeof(id), "%d", getpid());
            char* custom[] = {const_cast<char*>("ps"), const_cast<char*>("-p"),    id,
                              const_cast<char*>("-o"), const_cast<char*>("args="), nullptr};
            char* missing[] = {const_cast<char*>("ps"), const_cast<char*>("-p2147483647"), nullptr};
            char* invalid[] = {const_cast<char*>("ps"), const_cast<char*>("-o"),
                               const_cast<char*>("invalid"), nullptr};
            char* full[] = {const_cast<char*>("ps"), const_cast<char*>("-Af"), nullptr};
            char** args = command == 0   ? ps
                          : command == 1 ? top
                          : command == 2 ? bad
                          : command == 3 ? custom
                          : command == 4 ? missing
                          : command == 5 ? invalid
                                         : full;
            if (command == 16) {
                char* loader_args[] = {const_cast<char*>("child"), const_cast<char*>("loader-test"),
                                       nullptr};
                execve("/bin/child", loader_args, env);
            } else if (command == 15) {
                char* log_args[] = {const_cast<char*>("dmesg"), nullptr};
                execve("/bin/dmesg", log_args, env);
            } else if (command >= 7) {
                const char* name = command < 9    ? "lscpu"
                                   : command < 11 ? "lspci"
                                   : command < 13 ? "lsblk"
                                                  : "lsusb";
                const char* path = command < 9    ? "/bin/lscpu"
                                   : command < 11 ? "/bin/lspci"
                                   : command < 13 ? "/bin/lsblk"
                                                  : "/bin/lsusb";
                char* inventory[] = {const_cast<char*>(name),
                                     command % 2 == 0 ? const_cast<char*>("--json")
                                     : command == 9   ? const_cast<char*>("-nn")
                                                      : nullptr,
                                     nullptr};
                execve(path, inventory, env);
            } else
                execve(command == 1 || command == 2 ? "/bin/top" : "/bin/ps", args, env);
            _exit(254);
        }
        close(output[1]);
        static char text[262144];
        size_t used = 0;
        for (;;) {
            check(used + 1 < sizeof(text), "utility bounded output");
            const auto got = read(output[0], text + used, sizeof(text) - used - 1);
            check(got >= 0, "utility read");
            if (!got)
                break;
            used += got;
        }
        text[used] = 0;
        close(output[0]);
        int status;
        check(waitpid(tool, &status, 0) == tool && WIFEXITED(status) &&
                  WEXITSTATUS(status) == (command == 2 || command == 5                     ? 2
                                          : command == 4 || command == 13 || command == 14 ? 1
                                                                                           : 0),
              "utility status");
        if (command == 0 || command == 1)
            check(strstr(text, command ? "RSS-KiB" : "TIME") && strstr(text, "init") &&
                      (!command || strstr(text, "sample 2")),
                  "utility columns and samples");
        if (command == 3)
            check(!strncmp(text, "ps -p ", 6) && !strstr(text, "COMMAND"),
                  "ps header suppression and exec argv");
        if (command == 16)
            check(strstr(text, "runtime loader scopes/TLS/fork/destructors/reclamation passed"),
                  "runtime loader command");
        else if (command == 15)
            check(strstr(text, "cpu=") && strstr(text, "[info]"), "dmesg native output");
        else if (command >= 13)
            check(strstr(text, "unavailable"), "USB disabled inventory status");
        else if (command >= 7) {
            const char* expected = command % 2 == 0 ? "\"status\":\"complete\""
                                   : command < 9    ? "CPU: complete"
                                   : command < 11   ? " [8086:"
                                                    : "BLOCK: complete";
            if (!strstr(text, expected))
                printf("inventory command %d expected %s: %.512s\n", command, expected, text);
            check(strstr(text, expected), "inventory command output");
        }
        if (command == 6)
            check(strstr(text, "STIME") && strstr(text, "ps -Af"), "ps full listing");
    }
    print("userspace: native ps and batch top passed\n");
    print("userspace: CPU attribution, RSS, thread retirement and exec accounting passed\n");
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/capability.h>
#include <tunix/clock_page.hpp>
#include <tunix/sysctl.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
extern "C" int __tunix_fast_clock(clockid_t, timespec*);
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* reason) {
    if (!ok) {
        dprintf(2, "fast-clock: FAILED %s\n", reason);
        _exit(95);
    }
}

uint64_t raw() {
    timespec t{};
    check(!tunix_syscall6(TU_CLOCK_GETTIME, CLOCK_MONOTONIC, uintptr_t(&t), 0, 0, 0, 0),
          "raw read");
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

uint64_t read() {
    timespec t{};
    check(!clock_gettime(CLOCK_MONOTONIC, &t), "libc read");
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

void bracket() {
    const auto before = raw(), value = read(), after = raw();
    check(before <= value && value <= after, "raw/fast/raw ordering");
}

volatile sig_atomic_t signal_ok;

void signal_clock(int) {
    timespec t{};
    signal_ok = !clock_gettime(CLOCK_MONOTONIC, &t);
}

void reap(pid_t child) {
    int status = 0;
    check(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
              !WEXITSTATUS(status),
          "child clock mapping");
}

void select_fast(unsigned value) {
    tunix_sysctl_request r{};
    r.version = TUNIX_SYSCTL_VERSION;
    r.bytes = sizeof(r);
    r.operation = TU_SYSCTL_WRITE;
    r.value = value;
    strcpy(r.name, "kern.fast_clock");
    check(!tunix_sysctl(&r), "fast clock selection");
}
}
#endif
extern "C" void fast_clock_tests() {
#if TUNIX_SELF_TESTS
    const auto* page =
        reinterpret_cast<const tunix::clock::Page*>(getauxval(tunix::clock::auxiliary));
    check(page && !(uintptr_t(page) & 4095) && page->version == 1 && page->bytes == 4096 &&
              page->cpus,
          "clock auxv");
    const bool enabled = page->flags & tunix::clock::qualified_tsc;
    timespec sample{};
    check(__tunix_fast_clock(CLOCK_MONOTONIC, &sample) == int(enabled), "qualified selection");
    for (unsigned i = 0; i < 128; ++i)
        bracket();
    check(clock_gettime(CLOCK_MONOTONIC, reinterpret_cast<timespec*>(1)) == -1 && errno == EFAULT,
          "bad output remains EFAULT");
    check(mprotect(const_cast<tunix::clock::Page*>(page), 4096, PROT_READ | PROT_WRITE) == -1,
          "clock page write ceiling");
    check(munmap(const_cast<tunix::clock::Page*>(page), 4096) == -1, "clock page retained");
    auto* hinted = mmap(const_cast<tunix::clock::Page*>(page), 4096, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(hinted != page, "clock page cannot be replaced by a mapping hint");
    if (hinted != MAP_FAILED)
        check(!munmap(hinted, 4096), "release hinted mapping");
    if (enabled && (page->flags & tunix::clock::realtime_valid)) {
        timespec before{}, value{}, after{};
        check(!tunix_syscall6(TU_CLOCK_GETTIME, CLOCK_REALTIME, uintptr_t(&before), 0, 0, 0, 0) &&
                  __tunix_fast_clock(CLOCK_REALTIME, &value) == 1 &&
                  !tunix_syscall6(TU_CLOCK_GETTIME, CLOCK_REALTIME, uintptr_t(&after), 0, 0, 0, 0),
              "RTC-anchored fast realtime");
        const auto a = uint64_t(before.tv_sec) * 1000000000 + before.tv_nsec;
        const auto b = uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
        const auto c = uint64_t(after.tv_sec) * 1000000000 + after.tv_nsec;
        check(a <= b && b <= c, "realtime ordering");
    }
    timespec original_wall{};
    const bool restore_wall = !clock_gettime(CLOCK_REALTIME, &original_wall);
    const auto start = read();
    const timespec target{1800000000, 123456789};
    auto bad = target;
    bad.tv_nsec = 1000000000;
    check(clock_settime(CLOCK_REALTIME, &bad) == -1 && errno == EINVAL, "reject invalid UTC");
    check(clock_settime(CLOCK_REALTIME, reinterpret_cast<const timespec*>(1)) == -1 &&
              errno == EFAULT,
          "reject unreadable UTC");
    check(clock_settime(CLOCK_MONOTONIC, &target) == -1 && errno == EINVAL,
          "reject monotonic adjustment");
    const auto unprivileged = fork();
    if (!unprivileged) {
        check(!setuid(1000), "drop wall-clock authority");
        check(clock_settime(CLOCK_REALTIME, &target) == -1 && errno == EPERM,
              "unprivileged clock set");
        _exit(0);
    }
    reap(unprivileged);
    const auto confined = fork();
    if (!confined) {
        check(!tunix_cap_enter(), "confine wall-clock setter");
        check(clock_settime(CLOCK_REALTIME, &target) == -1 && errno == EPERM,
              "confined root clock set");
        _exit(0);
    }
    reap(confined);
    check(!clock_settime(CLOCK_REALTIME, &target), "privileged clock set");
    check(!clock_gettime(CLOCK_REALTIME, &sample) && sample.tv_sec == target.tv_sec &&
              sample.tv_nsec >= target.tv_nsec,
          "UTC step visible");
    timespec syscall_wall{};
    check(!tunix_syscall6(TU_CLOCK_GETTIME, CLOCK_REALTIME, uintptr_t(&syscall_wall), 0, 0, 0, 0) &&
              syscall_wall.tv_sec == target.tv_sec && syscall_wall.tv_nsec >= sample.tv_nsec,
          "UTC step agrees with syscall");
    check(read() >= start && read() - start < 1000000000, "UTC step preserves monotonic time");
    if (restore_wall) {
        const uint64_t elapsed = read() - start;
        const uint64_t fraction = original_wall.tv_nsec + elapsed;
        original_wall.tv_sec += fraction / 1000000000;
        original_wall.tv_nsec = fraction % 1000000000;
        check(!clock_settime(CLOCK_REALTIME, &original_wall), "restore test UTC");
    }
    cpu_set_t original{};
    check(!pthread_getaffinity_np(pthread_self(), sizeof(original), &original), "migration mask");
    auto previous = read();
    for (unsigned round = 0; round < 8; ++round)
        for (unsigned cpu = 0; cpu < 32; ++cpu) {
            if (!CPU_ISSET(cpu, &original))
                continue;
            cpu_set_t mask{};
            CPU_SET(cpu, &mask);
            check(!pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask),
                  "migration request");
            unsigned low, high, actual;
            for (unsigned tries = 0;; ++tries) {
                asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(actual) : : "memory");
                if (actual == cpu)
                    break;
                check(tries < 1000, "migration completion");
                sched_yield();
            }
            const auto current = read();
            check(current >= previous, "migration monotonicity");
            previous = current;
            bracket();
        }
    check(!pthread_setaffinity_np(pthread_self(), sizeof(original), &original),
          "restore placement");
    struct sigaction action{};
    action.sa_handler = signal_clock;
    sigemptyset(&action.sa_mask);
    check(!sigaction(SIGUSR1, &action, nullptr) && !raise(SIGUSR1) && signal_ok, "signal clock");
    action.sa_handler = SIG_DFL;
    check(!sigaction(SIGUSR1, &action, nullptr), "signal restore");
    const auto child = fork();
    if (!child) {
        bracket();
        _exit(0);
    }
    reap(child);
    const auto writer = fork();
    if (!writer) {
        // Test the actual PTE, not only permission-change API rejection.
        const_cast<volatile tunix::clock::Page*>(page)->version = 0;
        _exit(94);
    }
    int writer_status = 0;
    check(writer > 0 && waitpid(writer, &writer_status, 0) == writer &&
              WIFSIGNALED(writer_status) && WTERMSIG(writer_status) == SIGSEGV &&
              page->version == 1,
          "clock page hardware write protection");
    const auto replacement = fork();
    if (!replacement) {
        char* argv[] = {const_cast<char*>("child"), const_cast<char*>("fast-clock"), nullptr};
        char* env[] = {nullptr};
        execve("/bin/child", argv, env);
        _exit(94);
    }
    reap(replacement);
    select_fast(0);
    check(!__tunix_fast_clock(CLOCK_MONOTONIC, &sample), "forced syscall selection");
    bracket();
    select_fast(1);
    check(__tunix_fast_clock(CLOCK_MONOTONIC, &sample) == int(enabled), "qualification preserved");
    dprintf(
        1,
        "fast-clock: auxv, readonly mapping, migration, signal, fork/exec and fallback passed mode=%s\n",
        enabled ? "TSC" : "syscall");
#endif
}

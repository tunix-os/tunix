// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Native-host qualification/measurement of the production assembly helpers.
// The small host lock harness is not a tunix kernel or libc compatibility test.
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cpuid.h>
#include <cstdio>
#include <cstdlib>
#include <linux/futex.h>
#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" int __tunix_mwaitx(uint32_t*, uint32_t, uint32_t);
extern "C" int __tunix_umwait(uint32_t*, uint32_t, uint32_t);
using Helper = int (*)(uint32_t*, uint32_t, uint32_t);
unsigned ticks = 1024;
constexpr unsigned iterations = 100000;

static void pin(unsigned cpu) {
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    assert(!sched_setaffinity(0, sizeof(mask), &mask));
}

static bool qualify(Helper helper, unsigned cpu, unsigned bit) {
    const auto child = fork();
    assert(child >= 0);
    if (!child) {
        const rlimit no_core{0, 0};
        assert(!setrlimit(RLIMIT_CORE, &no_core));
        alarm(2); // A broken VMM/instruction must not hang the test runner.
        pin(cpu);
        unsigned a, b, c, d;
        if (bit == 1) {
            if (!__get_cpuid(0x80000001, &a, &b, &c, &d) || !(c & (1u << 29)))
                _exit(77);
        } else {
            if (!__get_cpuid_count(7, 0, &a, &b, &c, &d) || !(c & (1u << 5)))
                _exit(77);
        }
        alignas(64) uint32_t word = 0;
        // No matching store: each call must finish via its independent timer.
        for (unsigned i = 0; i < 1000; ++i)
            assert(helper(&word, 0, ticks) == 1);
        // Matching store before monitor/recheck must not wait for a new store.
        word = 1;
        assert(helper(&word, 0, ticks) == 1);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

struct alignas(64) Lock {
    uint32_t state = 0;
    uint64_t value = 0;
};

struct alignas(64) Stats {
    uint64_t waits = 0, wakes = 0, hardware = 0;
};

static void lock(Lock& l, Helper helper, bool pause, Stats& stats) {
    uint32_t value = 0;
    if (__atomic_compare_exchange_n(&l.state, &value, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
    for (unsigned i = 0;
         i < 4 && (helper || pause) && __atomic_load_n(&l.state, __ATOMIC_ACQUIRE) == value; ++i) {
        if (helper) {
            ++stats.hardware;
            helper(&l.state, value, ticks);
        } else
            asm volatile("pause" ::: "memory");
    }
    while (__atomic_exchange_n(&l.state, 2, __ATOMIC_ACQUIRE)) {
        ++stats.waits;
        const auto result =
            syscall(SYS_futex, &l.state, FUTEX_WAIT_PRIVATE, 2, nullptr, nullptr, 0);
        assert(result == 0 || errno == EAGAIN || errno == EINTR);
    }
}

static void unlock(Lock& l, Stats& stats) {
    if (__atomic_exchange_n(&l.state, 0, __ATOMIC_RELEASE) == 2) {
        ++stats.wakes;
        assert(syscall(SYS_futex, &l.state, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0) >= 0);
    }
}

static uint64_t now(clockid_t clock) {
    timespec time;
    assert(!clock_gettime(clock, &time));
    return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

static void benchmark(const char* name, Helper helper, bool pause,
                      const std::vector<unsigned>& cpus, bool independent) {
    uint64_t elapsed[9], cpu_time[9], waits = 0, wakes = 0, hardware = 0;
    for (unsigned round = 0; round < 11; ++round) {
        Lock locks[2];
        Stats stats[2];
        uint64_t thread_cpu[2];
        std::atomic<unsigned> ready{0}, go{0}, done{0};
        auto run = [&](unsigned id) {
            pin(cpus[id]);
            ready.fetch_add(1);
            while (!go.load())
                asm volatile("pause");
            const auto cpu_begin = now(CLOCK_THREAD_CPUTIME_ID);
            auto& l = locks[independent ? id : 0];
            for (unsigned i = 0; i < iterations; ++i) {
                lock(l, helper, pause, stats[id]);
                ++l.value;
                unlock(l, stats[id]);
            }
            thread_cpu[id] = now(CLOCK_THREAD_CPUTIME_ID) - cpu_begin;
            done.fetch_add(1);
            done.notify_one();
        };
        std::thread a(run, 0), b(run, 1);
        while (ready.load() != 2)
            std::this_thread::yield();
        const auto start = now(CLOCK_MONOTONIC);
        go.store(1);
        for (unsigned completed; (completed = done.load()) != 2;)
            done.wait(completed);
        const auto end = now(CLOCK_MONOTONIC);
        a.join();
        b.join();
        assert(locks[0].value + locks[1].value == 2 * iterations);
        if (round < 2)
            continue;
        elapsed[round - 2] = end - start;
        cpu_time[round - 2] = thread_cpu[0] + thread_cpu[1];
        for (auto& s : stats) {
            waits += s.waits;
            wakes += s.wakes;
            hardware += s.hardware;
        }
    }
    std::sort(elapsed, elapsed + 9);
    std::sort(cpu_time, cpu_time + 9);
    printf("host-wait mode=%s independent=%u cpus=%u,%u samples=9 operations=%u "
           "median_ns=%lu max_ns=%lu worker_cpu_ns=%lu waits=%lu wakes=%lu hardware=%lu\n",
           name, independent, cpus[0], cpus[1], 2 * iterations, elapsed[4], elapsed[8], cpu_time[4],
           waits, wakes, hardware);
}

int main(int argc, char** argv) {
    if (argc == 2)
        ticks = unsigned(std::strtoul(argv[1], nullptr, 10));
    assert(ticks > 0 && ticks <= 4096);
    cpu_set_t mask;
    assert(!sched_getaffinity(0, sizeof(mask), &mask));
    std::vector<unsigned> cpus;
    for (unsigned i = 0; i < CPU_SETSIZE; ++i)
        if (CPU_ISSET(i, &mask))
            cpus.push_back(i);
    if (cpus.size() < 2) {
        puts("host-wait: unavailable (need two allowed CPUs)");
        return 0;
    }
    bool mwaitx = true, waitpkg = true;
    for (unsigned i = 0; i < 2; ++i) {
        mwaitx &= qualify(__tunix_mwaitx, cpus[i], 1);
        waitpkg &= qualify(__tunix_umwait, cpus[i], 2);
    }
    printf("host-wait qualification mwaitx=%s waitpkg=%s ticks=%u\n",
           mwaitx ? "executed" : "unavailable", waitpkg ? "executed" : "unavailable", ticks);
    for (bool independent : {false, true}) {
        benchmark("park", nullptr, false, cpus, independent);
        benchmark("pause", nullptr, true, cpus, independent);
        if (mwaitx)
            benchmark("mwaitx", __tunix_mwaitx, false, cpus, independent);
        if (waitpkg)
            benchmark("waitpkg", __tunix_umwait, false, cpus, independent);
    }
    puts("host-wait: helper tests passed (unavailable backends are not execution coverage)");
}

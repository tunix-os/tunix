// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/usage.h>
#include <tunix/abi.h>
#include <tunix/cpu_clock.h>
#include <tunix/scheduling.h>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <ctime>

// Mirror only the public POSIX time fields across translation units. The tested
// implementation is compiled against Tunix headers, not hosted libc headers.
struct Timeval {
    int64_t seconds, microseconds;
};

struct Usage {
    Timeval user, system;
};

struct Ticks {
    int64_t user, system, child_user, child_system;
};

extern "C" int tested_getrusage(int, Usage*);
extern "C" int64_t tested_times(Ticks*);
extern "C" int64_t tested_clock();
extern "C" long tested_sysconf(int);

static tunix_usage sample;
static timespec cpu;
static bool fail;
static bool realtime = true;
static long online_cpus = 2;

extern "C" long __tunix_online_cpus() {
    return online_cpus;
}

extern "C" long __tunix_memory_pages(int available) {
    if (fail) {
        errno = EIO;
        return -1;
    }
    return available ? 2345 : 6789;
}

extern "C" int tested_clock_getcpuclockid(int, int*);

extern "C" long tunix_syscall6(long op, uintptr_t command, uintptr_t address, uintptr_t c,
                               uintptr_t d, uintptr_t e, uintptr_t f) {
    if (op == TU_THREAD_SCHEDULE) {
        assert(command == TU_SCHED_MAX && address == TU_SCHED_FIFO && !c && !d && !e && !f);
        return realtime ? TU_SCHED_RT_MAX : -TU_ENOTSUP;
    }
    assert(op == 549 && command == TU_CLOCK_LOOKUP && !c && !d && !e && !f);
    const auto& target = *reinterpret_cast<const tunix_clock_target*>(address);
    assert(!target.tid && !target.process_generation && !target.thread_incarnation);
    return fail ? -EPERM : 17;
}

extern "C" int tunix_usage_query(tunix_usage* out) {
    assert(out->version == 1 && out->bytes == sizeof(*out) && out->kind == TU_USAGE_PROCESS &&
           !out->reserved);
    if (fail) {
        errno = EIO;
        return -1;
    }
    *out = sample;
    return 0;
}

extern "C" int tested_clock_gettime(int id, timespec* out) {
    assert(id == 2);
    if (fail) {
        errno = EIO;
        return -1;
    }
    *out = cpu;
    return 0;
}

int main() {
    int clock_id = 0;
    errno = EDOM;
    assert(!tested_clock_getcpuclockid(42, &clock_id) && clock_id == 17 && errno == EDOM);
    assert(tested_clock_getcpuclockid(42, nullptr) == EINVAL && errno == EDOM);
    fail = true;
    assert(tested_clock_getcpuclockid(42, &clock_id) == EPERM && errno == EDOM);
    fail = false;
    assert(tested_sysconf(1) == 100);
    assert(tested_sysconf(12) == 2 && tested_sysconf(13) == 2);
    online_cpus = -1;
    errno = EDOM;
    assert(tested_sysconf(13) == -1 && errno == EDOM);
    online_cpus = 2;
    assert(tested_sysconf(14) == 6789 && tested_sysconf(15) == 2345);
    fail = true;
    assert(tested_sysconf(14) == -1 && errno == EIO);
    fail = false;
    errno = EDOM;
    assert(tested_sysconf(21) == 200809 && tested_sysconf(22) == 200809 && errno == EDOM);
    realtime = false;
    assert(tested_sysconf(21) == -1 && tested_sysconf(22) == -1 && errno == EDOM);
    assert(tested_sysconf(-1) == -1 && errno == EINVAL);
    Usage usage;
    Ticks ticks;
    assert(tested_getrusage(5, &usage) == -1 && errno == EINVAL);
    assert(tested_getrusage(0, nullptr) == -1 && errno == EFAULT);
    assert(tested_times(nullptr) == -1 && errno == EFAULT);
    sample.user_ns = 1999999999;
    sample.kernel_ns = 999;
    sample.children_user_ns = UINT64_MAX;
    sample.children_kernel_ns = 10000000;
    sample.sampled_ns = UINT64_MAX;
    assert(!tested_getrusage(0, &usage));
    assert(usage.user.seconds == 1 && usage.user.microseconds == 999999);
    assert(usage.system.seconds == 0 && usage.system.microseconds == 0);
    assert(!tested_getrusage(-1, &usage));
    assert(usage.user.seconds == int64_t(UINT64_MAX / 1000000000));
    assert(usage.user.microseconds == int64_t((UINT64_MAX % 1000000000) / 1000));
    assert(tested_times(&ticks) == int64_t(UINT64_MAX / 10000000));
    assert(ticks.user == 199 && ticks.system == 0 && ticks.child_system == 1);
    assert(ticks.child_user == int64_t(UINT64_MAX / 10000000));
    cpu = {1, 999999999};
    assert(tested_clock() == 1999999);
    cpu = {INT64_MAX / 1000000, (INT64_MAX % 1000000) * 1000};
    assert(tested_clock() == INT64_MAX);
    cpu.tv_nsec += 1000;
    assert(tested_clock() == -1);
    cpu = {INT64_MAX / 1000000 + 1, 0};
    assert(tested_clock() == -1);
    fail = true;
    assert(tested_getrusage(0, &usage) == -1 && errno == EIO);
    assert(tested_times(&ticks) == -1 && errno == EIO);
    assert(tested_clock() == -1);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/resource.h>
#include <sys/auxv.h>
#include <tunix/auxv.h>
#include <tunix/credential_limits.h>
#include <limits.h>
#include <pthread.h>
#include <tunix/exec_limits.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>
#include <string.h>
#include <tunix/usage.h>
#include <tunix/cpu_clock.h>
#include <tunix/scheduling.h>

extern "C" long __tunix_online_cpus();
extern "C" long __tunix_memory_pages(int);

namespace {
bool query(tunix_usage& value) {
    value = {TU_USAGE_VERSION, sizeof(value), TU_USAGE_PROCESS, 0, 0, 0, 0, 0, 0, 0};
    return tunix_usage_query(&value) == 0;
}

timeval microseconds(uint64_t ns) {
    return {time_t(ns / 1000000000), suseconds_t((ns % 1000000000) / 1000)};
}
}

extern "C" int getrusage(int who, struct rusage* result) {
    if (who != RUSAGE_SELF && who != RUSAGE_CHILDREN) {
        errno = EINVAL;
        return -1;
    }
    if (!result) {
        errno = EFAULT;
        return -1;
    }
    tunix_usage value;
    if (!query(value))
        return -1;
    const bool children = who == RUSAGE_CHILDREN;
    *result = {microseconds(children ? value.children_user_ns : value.user_ns),
               microseconds(children ? value.children_kernel_ns : value.kernel_ns)};
    return 0;
}

extern "C" size_t confstr(int name, char* buffer, size_t size) {
    constexpr char path[] = "/bin:/usr/bin";
    if (name != _CS_PATH) {
        errno = EINVAL;
        return 0;
    }
    if (size && buffer) {
        const size_t count = size < sizeof(path) ? size : sizeof(path);
        memcpy(buffer, path, count - 1);
        buffer[count - 1] = 0;
    }
    return sizeof(path);
}

extern "C" long sysconf(int name) {
    switch (name) {
    case _SC_PHYS_PAGES: {
        const int saved = errno;
        const auto pages = getauxval(TU_AT_PHYSICAL_PAGES_V1);
        errno = saved;
        // An older kernel may omit the bootstrap snapshot.
        if (!pages)
            return __tunix_memory_pages(0);
        if (pages > LONG_MAX) {
            errno = EOVERFLOW;
            return -1;
        }
        return long(pages);
    }
    case _SC_AVPHYS_PAGES:
        return __tunix_memory_pages(1);
    case _SC_NPROCESSORS_CONF:
    case _SC_NPROCESSORS_ONLN:
        // CPU hotplug/offline configuration is not implemented. Both queries
        // describe the admitted online set; nproc's current mask is separate.
        return __tunix_online_cpus();
    case _SC_CLK_TCK:
        return 100;
    case _SC_PAGESIZE:
        return 4096;
    case _SC_GETPW_R_SIZE_MAX:
    case _SC_GETGR_R_SIZE_MAX:
        // Initial scratch space only. Retry a larger account record on ERANGE.
        return 1024;
    case _SC_HOST_NAME_MAX:
        return HOST_NAME_MAX;
    case _SC_THREAD_ATTR_STACKSIZE:
    case _SC_THREAD_ATTR_STACKADDR:
    case _SC_ASYNCHRONOUS_IO:
        return 200809L;
    case _SC_PRIORITY_SCHEDULING:
    case _SC_THREAD_PRIORITY_SCHEDULING:
    case _SC_THREAD_PRIO_PROTECT:
    case _SC_THREAD_ROBUST_PRIO_PROTECT:
    case _SC_THREAD_PRIO_INHERIT:
    case _SC_THREAD_ROBUST_PRIO_INHERIT:
        return tunix_syscall6(TU_THREAD_SCHEDULE, TU_SCHED_MAX, TU_SCHED_FIFO, 0, 0, 0, 0) > 0
                   ? 200809L
                   : -1;
    case _SC_AIO_PRIO_DELTA_MAX:
        return 0;
    case _SC_AIO_MAX:
    case _SC_AIO_LISTIO_MAX:
        return -1; // Admission depends on the shared kernel metadata budget.
    case _SC_OPEN_MAX: {
        rlimit limit;
        return getrlimit(RLIMIT_NOFILE, &limit) ? -1 : long(limit.rlim_cur);
    }
    case _SC_NGROUPS_MAX:
        return TU_NGROUPS_MAX;
    case _SC_IOV_MAX:
        return TU_IOV_MAX;
    case _SC_ARG_MAX: {
        rlimit limit;
        return getrlimit(RLIMIT_STACK, &limit) ? -1
                                               : long(tunix_exec_arguments_limit(limit.rlim_cur));
    }
    case _SC_SYMLOOP_MAX:
        return 40;
    case _SC_THREAD_KEYS_MAX:
        return PTHREAD_KEYS_MAX;
    case _SC_JOB_CONTROL:
    case _SC_SAVED_IDS:
        return 1;
    // No claim of complete POSIX conformance: unsupported/indeterminate
    // feature queries return -1 without changing errno.
    case _SC_VERSION:
        return -1;
    default:
        errno = EINVAL;
        return -1;
    }
}

extern "C" clock_t times(struct tms* result) {
    if (!result) {
        errno = EFAULT;
        return -1;
    }
    tunix_usage value;
    if (!query(value))
        return -1;
    // All uint64 nanosecond values divided by 10^7 fit signed 64-bit clock_t.
    constexpr uint64_t ns_per_tick = 10000000;
    *result = {clock_t(value.user_ns / ns_per_tick), clock_t(value.kernel_ns / ns_per_tick),
               clock_t(value.children_user_ns / ns_per_tick),
               clock_t(value.children_kernel_ns / ns_per_tick)};
    return clock_t(value.sampled_ns / ns_per_tick);
}

extern "C" clock_t clock(void) {
    // Use the CPU clock directly, so child-account overflow cannot affect self.
    timespec value;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &value))
        return -1;
    if (value.tv_sec > INT64_MAX / CLOCKS_PER_SEC)
        return -1;
    const auto seconds = value.tv_sec * CLOCKS_PER_SEC;
    const auto fraction = value.tv_nsec / 1000;
    return seconds > INT64_MAX - fraction ? -1 : seconds + fraction;
}

extern "C" int clock_getcpuclockid(pid_t pid, clockid_t* result) {
    if (!result)
        return EINVAL;
    const tunix_clock_target target{pid, 0, 0, 0};
    const auto id =
        tunix_syscall6(TU_CLOCK_REFERENCE, TU_CLOCK_LOOKUP, uintptr_t(&target), 0, 0, 0, 0);
    if (id < 0)
        return int(-id);
    *result = int(id);
    return 0;
}

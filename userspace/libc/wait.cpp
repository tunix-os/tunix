// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "wait_internal.hpp"
#include "thread_internal.hpp"
#include <tunix/sync.h>

#include "wait_probe.hpp"

namespace {
tunix::sync::WaitProbe probe;
int selected = TUNIX_SYNC_AUTO;
int automatic_mode = TUNIX_SYNC_PAUSE;
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
__thread tunix_sync_stats counters;
// sem_post may run in a signal handler while another operation updates these
// diagnostics. Keep even diagnostic builds async-signal-safe and lossless.
#define COUNT(field) (__atomic_fetch_add(&counters.field, 1, __ATOMIC_RELAXED))
#else
#define COUNT(field) ((void)0)
#endif

void probe_fault(int, siginfo_t*, void* context) {
    auto& frame = *static_cast<ucontext_t*>(context);
    frame.rip = tunix::sync::WaitProbe::recover(frame.rip);
}
}

namespace tunix::sync {
void initialize_wait() {
    tunix_wait_info info{};
    if (tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0) ||
        info.version != 1 || info.bytes != sizeof(info))
        return;
    probe.qualify(info, probe_fault);
    // Prefer an execution-qualified hardware wait for bounded contention.
    if (probe.usable & TU_WAIT_MWAITX)
        automatic_mode = TUNIX_SYNC_MWAITX;
    else if (probe.usable & TU_WAIT_WAITPKG)
        automatic_mode = TUNIX_SYNC_WAITPKG;
}

static inline bool hardware_wait(int mode, const void* word, uint32_t expected) {
    if (mode == TUNIX_SYNC_MWAITX) {
        COUNT(hardware_attempts);
        __tunix_mwaitx(word, expected, probe.ticks);
    } else if (mode == TUNIX_SYNC_WAITPKG) {
        COUNT(hardware_attempts);
        __tunix_umwait(word, expected, probe.ticks);
    } else {
        return false;
    }
    return true;
}

bool wait_publication(const uint64_t* position, uint64_t expected) {
    // The monitor covers the cursor. Check the low word after arming to
    // detect a publication that arrived just before the instruction.
    return tunix_monitor32(reinterpret_cast<const uint32_t*>(position), uint32_t(expected));
}

void brief_wait(uint32_t* word, uint32_t expected, WaitKind kind) {
    int mode = __atomic_load_n(&selected, __ATOMIC_RELAXED);
    if (mode == TUNIX_SYNC_AUTO) {
        mode = automatic_mode;
        // Pinned N100 comparisons favor PAUSE/futex for mutex/RW acquisition,
        // while semaphore handoffs benefit from WAITPKG. Keep this exception
        // backend-specific; forced diagnostics still exercise every path.
        if (mode == TUNIX_SYNC_WAITPKG && kind == WaitKind::lock)
            mode = TUNIX_SYNC_PAUSE;
    }
    if (probe.cpus < 2 || mode == TUNIX_SYNC_PARK)
        return;
    // Fixed attempt count also bounds spinning when the TSC is not qualified.
    // No repeated RMW while another CPU owns the object.
    for (unsigned attempt = 0; attempt < 4 && load(word) == expected; ++attempt) {
        if (!hardware_wait(mode, word, expected)) {
            COUNT(pauses);
            asm volatile("pause" ::: "memory");
        }
    }
}

static int park_word(void* word, uint64_t expected, const timespec* timeout, bool shared,
                     int operation, Cancellation cancellation) {
    const auto syscall = cancellation == Cancellation::deferred
                             ? tunix::thread::cancellation_point(TU_FUTEX)
                             : long(TU_FUTEX);
    if (syscall < 0)
        return int(-syscall);
    COUNT(waits);
    return -int(tunix_syscall6(syscall, uintptr_t(word),
                               operation | (shared ? 0 : TU_FUTEX_PRIVATE), expected,
                               uintptr_t(timeout), 0, 0));
}

int park(uint32_t* word, uint32_t expected, const timespec* timeout, bool shared, clockid_t clock,
         Cancellation cancellation) {
    const int operation = !timeout                  ? TU_FUTEX_WAIT
                          : clock == CLOCK_REALTIME ? TU_FUTEX_WAIT_REALTIME
                                                    : TU_FUTEX_WAIT_MONOTONIC;
    return park_word(word, expected, timeout, shared, operation, cancellation);
}

int park64(uint64_t* word, uint64_t expected, const timespec* timeout, bool shared, clockid_t clock,
           Cancellation cancellation) {
    const int operation = !timeout                  ? TU_FUTEX_WAIT64
                          : clock == CLOCK_REALTIME ? TU_FUTEX_WAIT64_REALTIME
                                                    : TU_FUTEX_WAIT64_MONOTONIC;
    return park_word(word, expected, timeout, shared, operation, cancellation);
}

void wake(uint32_t* word, unsigned count, bool shared) {
    COUNT(wakes);
    tunix_syscall6(TU_FUTEX, uintptr_t(word), TU_FUTEX_WAKE | (shared ? 0 : TU_FUTEX_PRIVATE),
                   count, 0, 0, 0);
}

int deadline(clockid_t clock, const timespec* time) {
    if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME)
        return EINVAL;
    if (!time || time->tv_nsec < 0 || time->tv_nsec >= 1000000000)
        return EINVAL;
    // Negative seconds denote an expired deadline. Callers clamp these to zero
    // before entering the kernel, whose ABI accepts only unsigned boot time.
    if (time->tv_sec >= 0 &&
        uint64_t(time->tv_sec) > (UINT64_MAX - 1 - uint64_t(time->tv_nsec)) / 1000000000)
        return EINVAL;
    return 0;
}
}
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
extern "C" int tunix_sync_set_wait(int mode) {
    if (mode < TUNIX_SYNC_AUTO || mode > TUNIX_SYNC_WAITPKG)
        return EINVAL;
    if ((mode == TUNIX_SYNC_MWAITX && !(probe.usable & TU_WAIT_MWAITX)) ||
        (mode == TUNIX_SYNC_WAITPKG && !(probe.usable & TU_WAIT_WAITPKG)))
        return ENOTSUP;
    __atomic_store_n(&selected, mode, __ATOMIC_RELAXED);
    return 0;
}

extern "C" void tunix_sync_get_stats(tunix_sync_stats* out, int reset) {
    auto sample = [reset](uint64_t* value) {
        return reset ? __atomic_exchange_n(value, 0, __ATOMIC_RELAXED)
                     : __atomic_load_n(value, __ATOMIC_RELAXED);
    };
    out->waits = sample(&counters.waits);
    out->wakes = sample(&counters.wakes);
    out->hardware_attempts = sample(&counters.hardware_attempts);
    out->pauses = sample(&counters.pauses);
}

#endif

// Read-only startup result; diagnostics need not enable test counters or policy overrides.
extern "C" uint64_t tunix_sync_usable_waits() {
    return probe.usable;
}

extern "C" int tunix_monitor32(const volatile uint32_t* word, uint32_t expected) {
    if (!word || (uintptr_t(word) & 3) || probe.cpus < 2)
        return 0;
    int mode = __atomic_load_n(&selected, __ATOMIC_RELAXED);
    if (mode == TUNIX_SYNC_AUTO)
        mode = automatic_mode;
    return tunix::sync::hardware_wait(mode, const_cast<const uint32_t*>(word), expected);
}

extern "C" int tunix_wait32(uint32_t* word, uint32_t expected, const timespec* deadline,
                            tunix_wait_kind kind) {
    using namespace tunix::sync;
    if (!word || (uintptr_t(word) & 3) || (kind != TUNIX_WAIT_LOCK && kind != TUNIX_WAIT_EVENT))
        return EINVAL;
    if (deadline) {
        if (int error = tunix::sync::deadline(CLOCK_MONOTONIC, deadline))
            return error;
        if (deadline->tv_sec < 0)
            return load(word) == expected ? ETIMEDOUT : EAGAIN;
    }
    brief_wait(word, expected, kind == TUNIX_WAIT_LOCK ? WaitKind::lock : WaitKind::event);
    // The kernel rechecks the predicate while enrolling, closing the race
    // between this last userspace load and going to sleep.
    return load(word) == expected ? park(word, expected, deadline) : EAGAIN;
}

extern "C" int tunix_wake32(uint32_t* word, int count) {
    COUNT(wakes);
    return futex(word, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, count, nullptr);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "wait_internal.hpp"
#include "thread_internal.hpp"
#include <tunix/sync.h>

extern "C" {
int __tunix_mwaitx(const void*, uint32_t, uint32_t);
int __tunix_umwait(const void*, uint32_t, uint32_t);
#if TUNIX_SELF_TESTS
int __tunix_wait_probe_failure();
extern char __tunix_wait_probe_end[], __tunix_wait_probe_return[];
#endif
extern char __tunix_mwaitx_begin[], __tunix_mwaitx_end[], __tunix_mwaitx_fault[];
extern char __tunix_umwait_begin[], __tunix_umwait_end[], __tunix_umwait_fault[];
}

namespace {
uint64_t usable;
unsigned cpus = 1, ticks = 1;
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
    if (frame.rip >= uintptr_t(__tunix_mwaitx_begin) && frame.rip < uintptr_t(__tunix_mwaitx_end))
        frame.rip = uintptr_t(__tunix_mwaitx_fault);
    else if (frame.rip >= uintptr_t(__tunix_umwait_begin) &&
             frame.rip < uintptr_t(__tunix_umwait_end))
        frame.rip = uintptr_t(__tunix_umwait_fault);
#if TUNIX_SELF_TESTS
    else if (frame.rip == uintptr_t(__tunix_wait_probe_failure))
        frame.rip = uintptr_t(__tunix_wait_probe_return);
#endif
    else
        _exit(127); // Never conceal an unrelated startup fault.
}
}

namespace tunix::sync {
void initialize_wait() {
    tunix_wait_info info{};
    if (tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0) ||
        info.version != 1 || info.bytes != sizeof(info))
        return;
    cpus = info.cpus;
    // TSC deadline arithmetic is only used with a qualified common rate. Each
    // attempt gets at most 500 ns (4096 ticks), independent of loop/migration.
#if !TUNIX_SELF_TESTS
    if (!info.features || !info.tsc_hz)
        return;
#endif
    const uint64_t budget = info.tsc_hz / 2000000;
    ticks = budget ? (budget > 4096 ? 4096 : unsigned(budget)) : 1;
    // Probe once before constructors/threads, restoring dispositions and mask.
    // CPUID can be exposed by a VMM that still faults on actual CPL3 execution.
    const int saved_errno = errno;

    struct sigaction action = {};
    struct sigaction old_ill = {};
    struct sigaction old_segv = {};

    action.sa_sigaction = probe_fault;
    action.sa_flags = SA_SIGINFO;
    sigset_t mask, temporary;
    pthread_sigmask(SIG_SETMASK, nullptr, &mask);
    temporary = mask;
    sigdelset(&temporary, SIGILL);
    sigdelset(&temporary, SIGSEGV);
    if (sigaction(SIGILL, &action, &old_ill)) {
        errno = saved_errno;
        return;
    }
    if (sigaction(SIGSEGV, &action, &old_segv)) {
        sigaction(SIGILL, &old_ill, nullptr);
        errno = saved_errno;
        return;
    }
    pthread_sigmask(SIG_SETMASK, &temporary, nullptr);
#if TUNIX_SELF_TESTS
    if (__tunix_wait_probe_failure())
        _exit(127);
#endif
    alignas(64) uint32_t word = 0;
    if (info.tsc_hz && (info.features & TU_WAIT_MWAITX) && __tunix_mwaitx(&word, 0, ticks))
        usable |= TU_WAIT_MWAITX;
    if (info.tsc_hz && (info.features & TU_WAIT_WAITPKG) && __tunix_umwait(&word, 0, ticks))
        usable |= TU_WAIT_WAITPKG;
    pthread_sigmask(SIG_SETMASK, &mask, nullptr);
    sigaction(SIGSEGV, &old_segv, nullptr);
    sigaction(SIGILL, &old_ill, nullptr);
    errno = saved_errno;
    // Prefer an execution-qualified hardware wait for bounded contention.
    if (usable & TU_WAIT_MWAITX)
        automatic_mode = TUNIX_SYNC_MWAITX;
    else if (usable & TU_WAIT_WAITPKG)
        automatic_mode = TUNIX_SYNC_WAITPKG;
}

static inline bool hardware_wait(int mode, const void* word, uint32_t expected) {
    if (mode == TUNIX_SYNC_MWAITX) {
        COUNT(hardware_attempts);
        __tunix_mwaitx(word, expected, ticks);
    } else if (mode == TUNIX_SYNC_WAITPKG) {
        COUNT(hardware_attempts);
        __tunix_umwait(word, expected, ticks);
    } else {
        return false;
    }
    return true;
}

bool wait_publication(const uint64_t* position, uint64_t expected) {
    if (cpus < 2)
        return false;
    int mode = __atomic_load_n(&selected, __ATOMIC_RELAXED);
    if (mode == TUNIX_SYNC_AUTO)
        mode = automatic_mode;
    // The monitor covers the cursor. Check the low word after arming to
    // detect a publication that arrived just before the instruction.
    return hardware_wait(mode, position, uint32_t(expected));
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
    if (cpus < 2 || mode == TUNIX_SYNC_PARK)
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
    if ((mode == TUNIX_SYNC_MWAITX && !(usable & TU_WAIT_MWAITX)) ||
        (mode == TUNIX_SYNC_WAITPKG && !(usable & TU_WAIT_WAITPKG)))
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
    return usable;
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

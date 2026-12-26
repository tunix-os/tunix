// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <tunix/abi.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>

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

namespace tunix::sync {
/** Immutable after single-threaded startup. Both runtimes must prove
 * CPL3 execution before using a CPU wait instruction. The signal-frame
 * ABI differs, so the caller supplies the handler that locates RIP.
 */
struct WaitProbe {
    uint64_t usable = 0;
    unsigned cpus = 1, ticks = 1;

    static uintptr_t recover(uintptr_t pc) {
        if (pc >= uintptr_t(__tunix_mwaitx_begin) && pc < uintptr_t(__tunix_mwaitx_end))
            pc = uintptr_t(__tunix_mwaitx_fault);
        else if (pc >= uintptr_t(__tunix_umwait_begin) && pc < uintptr_t(__tunix_umwait_end))
            pc = uintptr_t(__tunix_umwait_fault);
#if TUNIX_SELF_TESTS
        else if (pc == uintptr_t(__tunix_wait_probe_failure))
            pc = uintptr_t(__tunix_wait_probe_return);
#endif
        else
            _exit(127); // Never conceal an unrelated startup fault.
        return pc;
    }

    void qualify(const tunix_wait_info& info, void (*fault)(int, siginfo_t*, void*)) {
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

        action.sa_sigaction = fault;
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
    }
};
} // namespace tunix::sync

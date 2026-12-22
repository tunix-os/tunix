// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/service.h>
#include <string.h>
#include <stdio.h>
#include <tunix/sync.h>

extern "C" void diagnostic_waitpkg();
extern "C" int __tunix_umwait(uint32_t*, uint32_t, uint32_t);

namespace {

// Controlled init already owns fixed console descriptors. Direct writes work
// before a terminal service exists and reach both the framebuffer and COM1.
// Messages use explicit CRLF because no line discipline translates LF here.
void print(const char* text) {
    size_t remaining = strlen(text);
    while (remaining) {
        const auto count = write(1, text, remaining);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return;
        text += count;
        remaining -= size_t(count);
    }
}

// Use the same qualified assembly helper as libc. No instruction is attempted
// when the startup fault probe or common-clock admission failed.
void wait_report() {
    tunix_wait_info info{};
    if (tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0) ||
        info.version != 1 || info.bytes != sizeof(info)) {
        print("diagnostic: wait information unavailable\r\n");
        return;
    }
    const auto usable = tunix_sync_usable_waits();
    char line[192];
    snprintf(line, sizeof(line),
             "diagnostic: wait advertised=%llu CPL3-usable=%llu TSC-Hz=%llu\r\n",
             (unsigned long long)info.features, (unsigned long long)usable,
             (unsigned long long)info.tsc_hz);
    print(line);
    if (!(usable & TU_WAIT_WAITPKG)) {
        print("diagnostic: WAITPKG skipped: common clock or execution unqualified\r\n");
        return;
    }
    alignas(64) uint32_t word = 0;
    unsigned completed = 0;
    // Keep production's <=500 ns/4096-tick limit, even on bare metal.
    const auto budget = info.tsc_hz / 2000000;
    const unsigned ticks = budget ? (budget > 4096 ? 4096 : unsigned(budget)) : 1;
    for (unsigned i = 0; i < 32; ++i)
        completed += __tunix_umwait(&word, 0, ticks) != 0;
    snprintf(line, sizeof(line), "diagnostic: WAITPKG CPL3 attempts=32 completed=%u ticks=%u\r\n",
             completed, ticks);
    print(line);
    print("diagnostic: execution only; residency/store-wake timing not qualified\r\n");
}

bool sleep_once() {
    timespec remaining{1, 0};
    while (nanosleep(&remaining, &remaining) < 0) {
        if (errno != EINTR)
            return false;
    }
    return true;
}

[[noreturn]] void fail(const char* reason) {
    print("diagnostic: FAILED ");
    print(reason);
    print("\r\n");
    // A broken timer must not turn a failed diagnostic into a tight print loop.
    // PID 1 exit is fatal and leaves the kernel's panic screen for capture.
    _exit(1);
}

} // namespace

extern "C" int main(int argc, char** argv, char**) {
    print("diagnostic: embedded preflight init starting\r\n");
    if (argc != 1 || !argv || getpid() != 1 || getppid() != 0 || gettid() != 1 ||
        tunix_service_role() != TU_ROLE_INIT)
        fail("init identity or authenticated role");

    struct stat root{}, console{};
    if (stat("/", &root) || !S_ISDIR(root.st_mode) || fstat(1, &console) ||
        !S_ISCHR(console.st_mode))
        fail("embedded root or console descriptor");
    print("diagnostic: embedded root and console ready\r\n");

    timespec before{}, after{};
    if (clock_gettime(CLOCK_MONOTONIC, &before) || !sleep_once() ||
        clock_gettime(CLOCK_MONOTONIC, &after) || after.tv_sec < before.tv_sec ||
        (after.tv_sec == before.tv_sec && after.tv_nsec <= before.tv_nsec))
        fail("monotonic clock or timer sleep");
    print("diagnostic: monotonic clock and timer sleep ready\r\n");

    wait_report();
    diagnostic_waitpkg();

    // Do not start services, a shell, or an input loop. Physical USB input and
    // storage are not prerequisites for observing this first bring-up stage.
    // The kernel replay worker preserves these reports for screenshot capture.
    print("diagnostic: hardware discovery results are in the boot output above\r\n");
    print("diagnostic: no disk logging; physical DMA protection is not qualified\r\n");
    print("diagnostic: preflight workload complete; remaining online\r\n");

    // PID 1 remains alive and sleeps without scrolling the completion screen.
    // Interrupt/firmware workers continue running; this is not a machine halt.
    for (;;) {
        if (!sleep_once())
            fail("idle timer sleep");
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/checked_copy.h>
#include <sys/auxv.h>
#include <pthread.h>
#include <string.h>
extern "C" size_t checked_copy_pku(void*, const void*, size_t, uintptr_t);
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* reason) {
    if (ok)
        return;
    write(2, "checked-copy: FAILED ", 21);
    write(2, reason, strlen(reason));
    write(2, "\n", 1);
    _exit(96);
}

void* pages(size_t bytes) {
    auto* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "map");
    return p;
}

void reap(pid_t pid, int expected = 0) {
    int status;
    check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
              WEXITSTATUS(status) == expected,
          "child result");
}

volatile sig_atomic_t caught, interrupted_copy;
uintptr_t helper_address;

void nested(int, siginfo_t*, void* raw) {
    const auto& context = *static_cast<ucontext_t*>(raw);
    if (context.rip >= helper_address && context.rip + 1 < helper_address + 4096) {
        const auto* instruction = reinterpret_cast<const uint8_t*>(context.rip);
        if (instruction[0] == 0xf3 && instruction[1] == 0xa4 && context.rcx)
            interrupted_copy = interrupted_copy + 1;
    }
    char local[8];
    if (tunix_copy_checked(local, "nested", 7) || memcmp(local, "nested", 7) ||
        tunix_copy_checked(local, reinterpret_cast<void*>(1), 1) != 1 ||
        tunix_copy_checked(reinterpret_cast<void*>(helper_address), local, 1) != 1)
        _exit(97);
    caught = caught + 1;
}

void ordinary_fault(int, siginfo_t*, void*) {
    _exit(42);
}

struct Race {
    char* memory;
    pid_t target;
    unsigned ready = 0, done = 0;
};

void* change_permissions(void* pointer) {
    auto& race = *static_cast<Race*>(pointer);
    __atomic_store_n(&race.ready, 1u, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 128; ++i) {
        check(!mprotect(race.memory, 4096, PROT_NONE), "race protect");
        if (!(i % 4))
            check(!tgkill(getpid(), race.target, SIGUSR1), "signal copying thread");
        sched_yield();
        check(!mprotect(race.memory, 4096, PROT_READ | PROT_WRITE), "race restore");
    }
    check(!munmap(race.memory, 4096), "race unmap");
    __atomic_store_n(&race.done, 1u, __ATOMIC_RELEASE);
    return nullptr;
}

struct SignalRace {
    pid_t target;
    unsigned done = 0;
};

void* interrupt_copies(void* pointer) {
    auto& race = *static_cast<SignalRace*>(pointer);
    while (!__atomic_load_n(&race.done, __ATOMIC_ACQUIRE)) {
        check(!tgkill(getpid(), race.target, SIGUSR1), "interrupt copy");
        sched_yield();
    }
    return nullptr;
}
}

extern "C" void checked_copy_tests() {
    const auto helper = getauxval(TU_AT_CHECKED_COPY_V1);
    check(helper && !(helper & 4095), "auxiliary entry");
    helper_address = helper;
    check(tunix_copy_checked(nullptr, nullptr, 0) == 0, "zero length");
    char small[32]{};
    errno = EBUSY;
    check(!tunix_copy_checked(small, "checked-copy", 13) && !strcmp(small, "checked-copy") &&
              errno == EBUSY,
          "copy and errno");
    check(tunix_copy_checked(small, reinterpret_cast<void*>(UINTPTR_MAX - 3), 8) == 8 &&
              tunix_copy_checked(reinterpret_cast<void*>(0x800000000000ull), small, 8) == 8 &&
              tunix_copy_checked(small, small, SIZE_MAX) == SIZE_MAX,
          "range and overflow");
    check(mprotect(reinterpret_cast<void*>(helper), 4096, PROT_READ | PROT_WRITE) == -1 &&
              munmap(reinterpret_cast<void*>(helper), 4096) == -1,
          "immutable helper");
    check(tunix_copy_checked(reinterpret_cast<void*>(helper), small, 1) == 1,
          "helper rejects stores");
    check(checked_copy_pku(small, "PKU", 4, helper) == 4 && !strcmp(small, "checked-copy"),
          "PKU denial is recoverable and never bypassed");

    auto* source = static_cast<char*>(pages(8192));
    auto* destination = static_cast<char*>(pages(8192));
    // Untouched demand-zero pages must populate, not return a false EFAULT.
    check(!tunix_copy_checked(destination, source, 8192), "demand zero");
    memset(source, 0x5a, 8192);
    memset(destination, 0x33, 8192);
    check(!mprotect(source + 4096, 4096, PROT_NONE), "source guard");
    check(tunix_copy_checked(destination, source + 4096 - 17, 34) == 17 &&
              !memcmp(destination, source, 17) && destination[17] == 0x33,
          "source boundary residual");
    check(!mprotect(source + 4096, 4096, PROT_READ | PROT_WRITE), "source restore");
    check(!mprotect(destination + 4096, 4096, PROT_READ), "destination guard");
    check(tunix_copy_checked(destination + 4096 - 19, source, 38) == 19 &&
              !memcmp(destination + 4096 - 19, source, 19) && destination[4096] == 0x33,
          "destination boundary residual");
    check(!mprotect(destination + 4096, 4096, PROT_READ | PROT_WRITE), "destination restore");

    auto child = fork();
    if (!child) {
        check(getauxval(TU_AT_CHECKED_COPY_V1) == helper, "fork helper address");
        check(!tunix_copy_checked(destination, source, 8192), "COW copy");
        _exit(0);
    }
    reap(child);
    check(destination[100] == 0x33, "COW isolation");
    child = fork();
    if (!child) {
        char* args[]{const_cast<char*>("child"), const_cast<char*>("checked-copy"), nullptr};
        execve("/bin/child", args, nullptr);
        _exit(99);
    }
    reap(child, 43);

    struct sigaction action{}, previous{};
    action.sa_sigaction = nested;
    action.sa_flags = SA_SIGINFO;
    check(!sigaction(SIGUSR1, &action, &previous) && !raise(SIGUSR1) && caught == 1,
          "copy from signal handler");
    child = fork();
    if (!child) {
        action = {};
        action.sa_sigaction = ordinary_fault;
        action.sa_flags = SA_SIGINFO;
        check(!sigaction(SIGSEGV, &action, nullptr), "ordinary fault handler");
        check(!mprotect(source, 4096, PROT_NONE), "ordinary guard");
        const volatile char byte = *static_cast<volatile char*>(source);
        (void)byte;
        _exit(99);
    }
    reap(child, 42);

    Race race{source, gettid()};
    pthread_t worker;
    check(!pthread_create(&worker, nullptr, change_permissions, &race), "race thread");
    while (!__atomic_load_n(&race.ready, __ATOMIC_ACQUIRE))
        sched_yield();
    unsigned attempts = 0;
    do {
        check(tunix_copy_checked(destination, source, 4096) <= 4096, "concurrent protection");
        ++attempts;
    } while (!__atomic_load_n(&race.done, __ATOMIC_ACQUIRE));
    check(!pthread_join(worker, nullptr) && attempts && caught > 1, "race completion");
    check(tunix_copy_checked(destination, source, 4096) == 4096, "unmapped source");

    constexpr size_t large = 2 * 1024 * 1024;
    auto* from = pages(large);
    auto* to = pages(large);
    memset(from, 0x69, large);
    memset(to, 0, large);
    SignalRace signals{gettid()};
    check(!pthread_create(&worker, nullptr, interrupt_copies, &signals), "signal thread");
    for (unsigned i = 0; i < 256 && !interrupted_copy; ++i)
        check(!tunix_copy_checked(to, from, large) && !memcmp(to, from, large),
              "copy resumes after nested handler fault");
    __atomic_store_n(&signals.done, 1u, __ATOMIC_RELEASE);
    check(!pthread_join(worker, nullptr) && interrupted_copy, "observed interrupted REP MOVSB");
    check(!munmap(from, large) && !munmap(to, large), "large release");
    check(!sigaction(SIGUSR1, &previous, nullptr), "restore signal");
    check(!munmap(source + 4096, 4096) && !munmap(destination, 8192), "release");
    constexpr char marker[] =
        "userspace: checked copies/boundaries/COW/fork/exec/signals/protection passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif

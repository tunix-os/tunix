// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Linux reference tests. No workload may proceed without locked SHSTK.
// Never turn protection off or "fix up" a DSO's advertised properties.
#include <asm/prctl.h>
#include <cassert>
#include <csetjmp>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <grp.h>
#include <string>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <x86gprintrin.h>

namespace {
// Observe hardware state before main and before the first test of libc's
// control transfers, even in the executable without an ELF declaration.
[[gnu::constructor]] void startup() {
    unsigned long features = 0;
    if (syscall(SYS_arch_prctl, ARCH_SHSTK_STATUS, &features) ||
        bool(features & ARCH_SHSTK_SHSTK) != bool(_get_ssp()))
        _exit(62);
    if (!features)
        _exit(63); // Negative control. Do not reach main or a plugin.
}

void check() {
    unsigned long features = 0;
    assert(syscall(SYS_arch_prctl, ARCH_SHSTK_STATUS, &features) == 0);
    assert(features == ARCH_SHSTK_SHSTK && _get_ssp());
    std::ifstream status("/proc/thread-self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.starts_with("x86_Thread_features_locked:") &&
            line.find("shstk") != std::string::npos)
            return;
    }
    std::fputs("Linux did not lock shadow stacks\n", stderr);
    std::abort();
}

volatile sig_atomic_t handled;

void nested(int sig) {
    if (sig == SIGUSR1)
        raise(SIGUSR2);
    handled = handled + 1;
}

void signals() {
    std::vector<char> storage(SIGSTKSZ);
    stack_t stack{storage.data(), 0, storage.size()};
    assert(sigaltstack(&stack, nullptr) == 0);
    struct sigaction action{};
    action.sa_handler = nested;
    action.sa_flags = SA_ONSTACK;
    assert(sigemptyset(&action.sa_mask) == 0);
    assert(sigaction(SIGUSR1, &action, nullptr) == 0);
    assert(sigaction(SIGUSR2, &action, nullptr) == 0);
    assert(raise(SIGUSR1) == 0 && handled == 2);
    stack.ss_flags = SS_DISABLE;
    assert(sigaltstack(&stack, nullptr) == 0);
    check();
}

[[gnu::noinline]] void jump(sigjmp_buf& env) {
    siglongjmp(env, 1);
}

void exercise() {
    check();
    sigjmp_buf env;
    if (!sigsetjmp(env, 1))
        jump(env);
    check();
    void* image = dlopen("/plugin.so", RTLD_NOW | RTLD_LOCAL);
    if (!image) {
        std::fprintf(stderr, "guest dlopen: %s\n", dlerror());
        std::abort();
    }
    auto invoke = reinterpret_cast<void (*)(void (*)())>(dlsym(image, "invoke"));
    assert(invoke);
    for (unsigned i = 1; i <= 2; ++i) {
        try {
            invoke(check);
            std::abort();
        } catch (unsigned calls) {
            assert(i == calls);
        }
    }
    assert(dlclose(image) == 0);
    check();
}
} // namespace

int main() {
    assert(setgroups(0, nullptr) == 0 && setgid(65534) == 0 && setuid(65534) == 0);
    check();
    signals();
    exercise();
    std::thread(exercise).join();
    const auto child = fork();
    assert(child >= 0);
    if (!child) {
        check();
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    check();
    puts("LX runtime passed");
}

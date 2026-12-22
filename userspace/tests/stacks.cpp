// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/resource.h>
#include <tunix.h>
#include <sys/wait.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool okay, const char* what) {
    if (!okay) {
        dprintf(2, "stacks: FAILED %s errno=%d\n", what, errno);
        _exit(96);
    }
}

// Volatile page touches retain the large frame and exercise compiler probes,
// demand faults and independent COW stack growth after fork.
template <size_t Bytes> __attribute__((noinline)) void touch() {
    volatile unsigned char data[Bytes];
    for (size_t at = 0; at < Bytes; at += 4096)
        data[at] = unsigned(at / 4096);
    for (size_t at = 0; at < Bytes; at += 4096)
        check(data[at] == static_cast<unsigned char>(at / 4096), "stack contents");
}

void reap(pid_t child, int expected_signal = 0) {
    int status = 0;
    check(waitpid(child, &status, 0) == child, "wait");
    check(expected_signal ? WIFSIGNALED(status) && WTERMSIG(status) == expected_signal
                          : WIFEXITED(status) && !WEXITSTATUS(status),
          "child status");
}

void* thread(void*) {
    touch<512 * 1024>();
    return nullptr;
}

volatile sig_atomic_t handled;

void handler(int) {
    touch<32 * 1024>();
    handled = 1;
}
}

extern "C" void stack_tests() {
    rlimit original{};
    check(!getrlimit(RLIMIT_STACK, &original) && original.rlim_cur == 8 * 1024 * 1024,
          "default main limit");
    touch<512 * 1024>();
    auto old = signal(SIGUSR1, handler);
    check(old != SIG_ERR && !raise(SIGUSR1) && handled, "signal stack growth");
    signal(SIGUSR1, old);
    pthread_t worker;
    check(!pthread_create(&worker, nullptr, thread, nullptr) && !pthread_join(worker, nullptr),
          "default pthread large frame");

    auto child = fork();
    check(child >= 0, "overflow fork");
    if (!child) {
        signal(SIGSEGV, SIG_DFL);
        rlimit small{1024 * 1024, original.rlim_max};
        check(!setrlimit(RLIMIT_STACK, &small), "lower soft limit");
        touch<2 * 1024 * 1024>();
        _exit(1);
    }
    reap(child, SIGSEGV);
    child = fork();
    check(child >= 0, "growth fork");
    if (!child) {
        rlimit larger{16 * 1024 * 1024, original.rlim_max};
        check(!setrlimit(RLIMIT_STACK, &larger), "raise soft limit");
        touch<9 * 1024 * 1024>();
        _exit(0);
    }
    reap(child);
    // Exec resamples libc's pthread default; fork alone must retain it.
    for (unsigned unlimited = 0; unlimited < 2; ++unlimited) {
        child = fork();
        check(child >= 0, "exec fork");
        if (!child) {
            rlimit selected{unlimited ? RLIM_INFINITY : 3 * 1024 * 1024, original.rlim_max};
            check(!setrlimit(RLIMIT_STACK, &selected), "exec limit");
            pthread_attr_t attr;
            size_t bytes = 0;
            check(!pthread_attr_init(&attr) && !pthread_attr_getstacksize(&attr, &bytes) &&
                      bytes == original.rlim_cur,
                  "fork preserves pthread startup default");
            char* args[]{const_cast<char*>("child"),
                         const_cast<char*>(unlimited ? "--stack-unlimited" : "--stack-limit"),
                         nullptr};
            execv("/bin/child", args);
            _exit(2);
        }
        reap(child);
    }
    child = fork();
    check(child >= 0, "hard limit fork");
    if (!child) {
        rlimit capped{1024 * 1024, 1024 * 1024};
        check(!setrlimit(RLIMIT_STACK, &capped) && !setuid(1234), "drop stack-limit authority");
        capped.rlim_max *= 2;
        check(setrlimit(RLIMIT_STACK, &capped) == -1 && errno == EPERM,
              "unprivileged hard limit raise");
        _exit(0);
    }
    reap(child);
    // No user store/probe precedes this read: its kernel copyout must expand
    // the main stack without trying to upgrade a held topology reader.
    int pipefd[2];
    check(!pipe(pipefd) && write(pipefd[1], "x", 1) == 1, "copyout fixture");
    long copied;
    asm volatile("subq $2097152, %%rsp; movq %%rsp, %%rsi; syscall; addq $2097152, %%rsp"
                 : "=a"(copied)
                 : "a"(TU_READ), "D"(pipefd[0]), "d"(1)
                 : "rsi", "rcx", "r11", "cc", "memory");
    check(copied == 1, "copyout stack expansion");
    close(pipefd[0]);
    close(pipefd[1]);
    rlimit after{};
    check(!getrlimit(RLIMIT_STACK, &after) && after.rlim_cur == original.rlim_cur &&
              after.rlim_max == original.rlim_max,
          "child limits are independent");
    rlimit invalid{2, 1};
    check(setrlimit(RLIMIT_STACK, &invalid) == -1 && errno == EINVAL, "soft/hard ordering");
    puts("stacks: demand growth, limits, guard overflow, pthreads, signals, fork/exec passed");
}
#endif

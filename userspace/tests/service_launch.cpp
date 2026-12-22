// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/service.h>
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* message) {
    if (!ok) {
        printf("service-launch: FAILED %s errno=%d\n", message, errno);
        _exit(91);
    }
}

void collect(pid_t child, int expected) {
    int status;
    check(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
              WEXITSTATUS(status) == expected,
          "child completion");
}

void stopped(pid_t child) {
    int status;
    check(child > 0 && waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status),
          "controlled child ready");
}

pid_t start_after_cleanup() {
    // waitpid publishes status before the reaper necessarily drops its final
    // process pin. The role ceiling deliberately includes that retained owner.
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        const auto child = tunix_service_start(TU_ROLE_EDU);
        if (child >= 0 || errno != EAGAIN) {
            return child;
        }
        const timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    }
    return -1;
}

int clone_child(void*) {
    _exit(92);
}
}

extern "C" void service_launch_tests() {
    check(tunix_service_role() == TU_ROLE_INIT, "boot init role");
    check(tunix_service_start(TU_ROLE_INIT) == -1 && errno == EPERM, "init boot only");
    check(tunix_service_start(0xffffffff) == -1 && errno == EPERM, "unknown role denied");
    check(tunix_syscall6(TU_SERVICE_CONTROL, TU_SERVICE_SELF, 1, 0, 0, 0, 0) == -EINVAL &&
              tunix_syscall6(TU_SERVICE_CONTROL, TU_SERVICE_START, TU_ROLE_EDU, 1, 0, 0, 0) ==
                  -EINVAL,
          "reserved arguments denied");
    auto* stack = static_cast<char*>(
        mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(stack != MAP_FAILED, "clone stack");
    constexpr uint64_t flags[]{TU_CLONE_VM, TU_CLONE_FILES};
    for (auto flag : flags) {
        check(clone(clone_child, stack + 65536, int(flag) | int(TU_SIGCHLD), nullptr, nullptr,
                    nullptr, nullptr) == -1 &&
                  errno == EPERM,
              "role state cannot be shared with an ordinary process");
    }
    munmap(stack, 65536);
    auto child = fork();
    check(child >= 0, "ordinary fork");
    if (!child) {
        check(tunix_service_role() == TU_ROLE_NONE, "fork drops role");
        check(tunix_service_start(TU_ROLE_EDU) == -1 && errno == EPERM,
              "root UID and parent role confer no start authority");
        char name[] = "/usr/libexec/drivers/edu-drv", mode[] = "--service-bootstrap";
        char* args[]{name, mode, nullptr};
        char* env[]{nullptr};
        execve(name, args, env);
        _exit(93);
    }
    collect(child, 77); // Signed ordinary exec must not bootstrap a role.

    // Poison inheritable context: controlled starts must use fresh kernel-owned
    // defaults rather than copies. The driver verifies env, IDs, signals and FDs.
    check(!setenv("LD_PRELOAD", "/unapproved", 1), "environment setup");
    const auto fd = open("/dev/null", O_RDWR);
    check(fd >= 3, "extra descriptor setup");
    struct sigaction ignored{};
    ignored.sa_handler = SIG_IGN;
    struct sigaction old{};
    check(!sigaction(SIGUSR1, &ignored, &old), "signal setup");
    for (unsigned round = 0; round < 3; ++round) {
        auto first = start_after_cleanup();
        auto second = start_after_cleanup();
        stopped(first);
        stopped(second);
        check(tunix_service_start(TU_ROLE_EDU) == -1 && errno == EAGAIN, "role instance ceiling");
        check(!kill(first, SIGCONT), "resume exec-loss check");
        collect(first, 42);
        auto replacement = start_after_cleanup();
        stopped(replacement);
        check(!kill(second, SIGKILL), "kill service");
        int status;
        check(waitpid(second, &status, 0) == second && WIFSIGNALED(status) &&
                  WTERMSIG(status) == SIGKILL,
              "killed service retirement");
        check(!kill(replacement, SIGCONT), "replacement resume");
        collect(replacement, 42);
    }
    check(!sigaction(SIGUSR1, &old, nullptr), "restore signal");
    close(fd);
    unsetenv("LD_PRELOAD");
    check(tunix_service_role() == TU_ROLE_INIT, "parent authority retained");
    printf("service-launch: controlled context, fork/exec denial, limits and restart passed\n");
}
#endif

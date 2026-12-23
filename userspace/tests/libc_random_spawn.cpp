// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/cpu_features.h>
#include <tunix/capability.h>
#include <tunix/exec_limits.h>
#include <tunix.h>
#include <sys/random.h>
#include <spawn.h>
#include <tunix/confinement.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <poll.h>
#include <sys/uio.h>
#include <pthread.h>
#include <sys/wait.h>
#include <sys/resource.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* why) {
    if (!ok) {
        printf("random/spawn: FAILED %s errno=%d\n", why, errno);
        _exit(108);
    }
}

void* fill(void* buffer) {
    arc4random_buf(buffer, 4096);
    return nullptr;
}

void exec_environment_tests() {
    char image[] = "child", mode[] = "execvpe-environment";
    char* args[]{image, mode, nullptr};
    char path[] = "PATH=/no-such-directory", value[] = "EXECVPE_TEST=child";
    char* environment[]{path, value, nullptr};
    for (unsigned kind = 0; kind != 3; ++kind) {
        const auto child = fork();
        check(child >= 0, "fork execvpe fixture");
        if (!child) {
            check(!setenv("EXECVPE_TEST", "parent", 1), "caller environment");
            if (kind == 0)
                check(!setenv("PATH", "/no-such-directory:/bin/child:/bin", 1), "search PATH");
            else if (kind == 1)
                check(!setenv("PATH", "/no-such-directory", 1), "absolute path bypasses PATH");
            else
                check(!chdir("/bin") && !setenv("PATH", ":/no-such-directory", 1),
                      "empty PATH entry");
            check(execvpe("", args, environment) == -1 && errno == ENOENT, "empty exec name");
            execvpe(kind == 1 ? "/bin/child" : image, args, environment);
            _exit(109);
        }
        int status;
        check(waitpid(child, &status, 0) == child && !status,
              "execvpe installed supplied environment");
    }
    puts("userspace: execvpe PATH and explicit environment passed");
}

void exec_argument_limit_tests() {
    char image[] = "child", mode[] = "exec-large-environment", empty[] = "EXEC_EMPTY=1";
    char* args[]{image, mode, nullptr};
    char* no_args[]{nullptr};
    char* empty_env[]{empty, nullptr};
    auto* word = static_cast<char*>(malloc(TU_ARG_STR_MAX + 1));
    check(word && sysconf(_SC_ARG_MAX) == 2 * 1024 * 1024, "default exec budget");
    memset(word, 'x', TU_ARG_STR_MAX);
    memcpy(word, "PAYLOAD=", 8);
    word[TU_ARG_STR_MAX] = 0;
    char* env[9]{};
    for (unsigned i = 0; i != 8; ++i)
        env[i] = word;
    check(execve("/bin/child", args, env) == -1 && errno == E2BIG, "per-string exec limit");
    word[TU_ARG_STR_MAX - 1] = 0;

    for (unsigned kind = 0; kind != 3; ++kind) {
        const auto child = fork();
        check(child >= 0, "fork exec budget fixture");
        if (!child) {
            if (kind == 0) {
                rlimit limit{};
                check(!getrlimit(RLIMIT_STACK, &limit), "read exec stack limit");
                limit.rlim_cur = 1024 * 1024;
                check(!setrlimit(RLIMIT_STACK, &limit) && sysconf(_SC_ARG_MAX) == 256 * 1024,
                      "reduced exec budget");
                check(execve("/bin/child", args, env) == -1 && errno == E2BIG,
                      "aggregate exec limit");
                _exit(0);
            }
            execve("/bin/child", kind == 1 ? args : no_args, kind == 1 ? env : empty_env);
            _exit(109);
        }
        int status;
        check(waitpid(child, &status, 0) == child && !status, "exec budget child result");
    }
    free(word);
    puts("userspace: stack-derived exec budget and per-string limit passed");
}

__attribute__((target("avx512f"))) void wide_state_test(unsigned char* output, long count) {
    alignas(64) uint64_t original[8]{1, 2, 3, 4, 5, 6, 7, 8}, observed[8]{};
    const uint64_t mask = 0x5aa55aa55aa55aa5ull;
    uint64_t observed_mask;
    long result;
    asm volatile(
        "vmovdqu64 %7, %%zmm0; kmovq %8, %%k1; syscall; vmovdqu64 %%zmm0, %1; kmovq %%k1, %2"
        : "=a"(result), "=m"(observed), "=&r"(observed_mask)
        : "a"(TU_GETRANDOM), "D"(output), "S"(count), "d"(0), "m"(original), "r"(mask)
        : "rcx", "r11", "memory", "cc", "zmm0", "k1");
    check(result == count && observed_mask == mask && !memcmp(original, observed, sizeof(original)),
          "AVX-512/opmask syscall preservation");
}

__attribute__((target("avx2"))) void state_test(unsigned char* output, long count) {
    // Direct syscall, not the C ABI (which permits libc to clobber vector regs).
    alignas(32) uint64_t original[4]{1, 2, 3, 4}, observed[4]{};
    register uintptr_t r10 asm("r10") = 0, r8 asm("r8") = 0, r9 asm("r9") = 0;
    long result;
    asm volatile("vmovdqu %7, %%ymm0; syscall; vmovdqu %%ymm0, %1"
                 : "=a"(result), "=m"(observed)
                 : "a"(TU_GETRANDOM), "D"(output), "S"(count), "d"(0), "r"(r10), "m"(original),
                   "r"(r8), "r"(r9)
                 : "rcx", "r11", "memory", "cc", "ymm0");
    check(result == count && !memcmp(original, observed, sizeof(original)),
          "SIMD syscall preservation");
}
}

extern "C" void libc_random_spawn_tests() {
    exec_environment_tests();
    exec_argument_limit_tests();
    unsigned char a[4096], b[4096];
    check(getentropy(a, 256) == 0, "getentropy");
    check(getentropy(a, 257) == -1 && errno == EINVAL, "entropy bound");
    check(getrandom(a, 32, 8) == -1 && errno == EINVAL, "random flags");
    check(getrandom(reinterpret_cast<void*>(1), 32, 0) == -1 && errno == EFAULT, "random pointer");
    check(getrandom(nullptr, 0, 0) == 0, "empty random");
    // Keep wide state live even when getrandom uses a narrower batch or
    // finishes a mixed AVX-512/AVX2 request with a scalar tail.
    constexpr long sizes[] = {511, 512, 513, 1023, 1024, 1536, 1537, 4096};
    for (auto count : sizes) {
        if (__tunix_cpu_features & TU_CPU_AVX2)
            state_test(a, count);
        if (__tunix_cpu_features & TU_CPU_AVX512)
            wide_state_test(a, count);
    }
    auto* mapping = static_cast<unsigned char*>(
        mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(mapping != MAP_FAILED && !mprotect(mapping + 4096, 4096, PROT_READ),
          "random partial-copy fixture");
    check(getrandom(mapping, 8192, 0) == 4096 && getrandom(mapping + 4096, 32, 0) == -1 &&
              errno == EFAULT,
          "random partial count and copyout failure");
    check(!munmap(mapping, 8192), "random partial-copy cleanup");

    int fd = open("/dev/random", O_RDWR | O_NONBLOCK);
    int urandom = open("/dev/urandom", O_RDONLY | O_NONBLOCK);
    check(fd >= 0 && urandom >= 0, "random devices");
    pollfd pollers[2]{{fd, POLLIN | POLLOUT, 0}, {urandom, POLLIN, 0}};
    check(poll(pollers, 2, 0) == 2 && (pollers[0].revents & POLLOUT), "seeded readiness");
    check(write(fd, "supplement", 10) == 10, "supplemental input");
    iovec vectors[2]{{a, 100}, {a + 100, 3996}};
    check(readv(fd, vectors, 2) == 4096 && read(urandom, b, sizeof(b)) == 4096 &&
              memcmp(a, b, sizeof(a)),
          "device vectors");
    close(fd);
    close(urandom);
    pthread_t worker;
    check(!pthread_create(&worker, nullptr, fill, b), "random thread");
    arc4random_buf(a, sizeof(a));
    check(!pthread_join(worker, nullptr) && memcmp(a, b, sizeof(a)), "concurrent outputs");
    check(arc4random_uniform(0) == 0 && arc4random_uniform(1) == 0, "uniform endpoints");
    for (unsigned i = 0; i < 100; ++i)
        check(arc4random_uniform(7) < 7, "uniform bounds");
    int pipefd[2];
    check(!pipe(pipefd), "fork random pipe");
    const auto forked = fork();
    check(forked >= 0, "fork random");
    if (!forked) {
        close(pipefd[0]);
        arc4random_buf(b, 32);
        _exit(write(pipefd[1], b, 32) == 32 ? 0 : 1);
    }
    close(pipefd[1]);
    arc4random_buf(a, 32);
    int status;
    check(read(pipefd[0], b, 32) == 32 && memcmp(a, b, 32) &&
              waitpid(forked, &status, 0) == forked && status == 0,
          "fork independent output");
    close(pipefd[0]);

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    check(!posix_spawn_file_actions_init(&actions) && !posix_spawnattr_init(&attr), "spawn init");
    check(!posix_spawn_file_actions_addchdir(&actions, "/dev") &&
              !posix_spawn_file_actions_addopen(&actions, 9, "zero", O_RDONLY, 0) &&
              !posix_spawn_file_actions_adddup2(&actions, 9, 10) &&
              !posix_spawn_file_actions_addclose(&actions, 9),
          "spawn actions");
    sigset_t mask = 1ull << (SIGUSR1 - 1), defaults = 1ull << (SIGUSR2 - 1);
    check(!posix_spawnattr_setsigmask(&attr, &mask) &&
              !posix_spawnattr_setsigdefault(&attr, &defaults) &&
              !posix_spawnattr_setpgroup(&attr, 0) &&
              !posix_spawnattr_setflags(
                  &attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP |
                             POSIX_SPAWN_SETSCHEDULER | POSIX_SPAWN_SETSCHEDPARAM),
          "spawn attributes");
    char program[] = "child", mode[] = "spawn-test", environment[] = "TUNIX_SPAWN=ok";
    char* args[]{program, mode, nullptr};
    char* env[]{environment, nullptr};
    pid_t child = -1;
    errno = EIO;
    check(!posix_spawnp(&child, "child", &actions, &attr, args, env) && errno == EIO,
          "spawn PATH and errno");
    check(waitpid(child, &status, 0) == child && status == 0, "spawn child state");
    child = -1;
    check(posix_spawn(&child, "/no-such-spawn", nullptr, nullptr, args, env) == ENOENT &&
              child == -1,
          "exec failure delivery");
    check(!posix_spawn_file_actions_adddup2(&actions, 255, 12), "bad source action");
    check(posix_spawn(&child, "/bin/child", &actions, nullptr, args, env) == EBADF,
          "action failure delivery");
    int policy = -1;
    sched_param priority{1};
    check(!posix_spawnattr_setschedpolicy(&attr, SCHED_FIFO) &&
              !posix_spawnattr_getschedpolicy(&attr, &policy) && policy == SCHED_FIFO &&
              !posix_spawnattr_setschedparam(&attr, &priority) &&
              !posix_spawnattr_getschedparam(&attr, &priority) && priority.sched_priority == 1,
          "spawn scheduling attributes");
    // The next case tests descriptor inheritance and the private error pipe.
    // Its child can run under a scheduler that does not implement SCHED_FIFO.
    check(!posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF |
                                               POSIX_SPAWN_SETPGROUP),
          "spawn descriptor fixture attributes");
    check(!posix_spawn_file_actions_destroy(&actions) && !posix_spawn_file_actions_init(&actions),
          "spawn action reset");
    const int directory = open("/dev", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    check(directory >= 0 && !posix_spawn_file_actions_addfchdir_np(&actions, directory),
          "descriptor working directory");
    for (int descriptor = 3; descriptor <= 9; ++descriptor)
        check(!posix_spawn_file_actions_addclose(&actions, descriptor), "reserve action fd range");
    check(!posix_spawn_file_actions_addopen(&actions, 10, "zero", O_RDONLY | O_CLOEXEC, 0) &&
              !posix_spawn_file_actions_adddup2(&actions, 10, 10),
          "same-FD CLOEXEC action");
    check(!posix_spawn(&child, "/bin/child", &actions, &attr, args, env) &&
              waitpid(child, &status, 0) == child && status == 0,
          "private error channel and same-FD inheritance");
    check(!posix_spawn_file_actions_destroy(&actions) && !posix_spawnattr_destroy(&attr),
          "spawn destroy");
    check(!close(directory), "close spawn directory");
    const int executable = open("/bin/keytest", O_EXEC | O_CLOEXEC);
    check(executable >= 0, "open descriptor executable");
    char forbidden;
    check(read(executable, &forbidden, 1) == -1 && errno == EPERM,
          "execute-only descriptor has no data rights");
    const int limited = dup(executable);
    check(limited >= 0 && !tunix_fd_rights_limit(limited, TU_RIGHT_STAT) &&
              fexecve(limited, args, env) == -1 && errno == EPERM && !close(limited),
          "descriptor execution respects attenuation");
    const pid_t confined = fork();
    check(confined >= 0, "descriptor exec fork");
    if (!confined) {
        char mode[] = "descriptor-exec";
        char descriptor[16];
        snprintf(descriptor, sizeof(descriptor), "%d", executable);
        char* command[] = {program, mode, descriptor, nullptr};
        check(!tunix_cap_enter() && !tunix_confine(TU_ALLOW_EXEC),
              "enter capability mode before descriptor exec");
        fexecve(executable, command, env);
        check(false, "execute static image by descriptor in capability mode");
    }
    check(waitpid(confined, &status, 0) == confined && status == 0 && !close(executable),
          "confined descriptor executable and CLOEXEC");
    puts("userspace: Fortuna devices, random APIs and spawn lifecycle passed");
}
#endif

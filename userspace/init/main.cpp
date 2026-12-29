// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

extern "C" void device_tests();
extern "C" void process_accounting_tests();
extern "C" void workload_runtime_tests();
extern "C" void nic_tests();
extern "C" void nic_native_tests();
extern "C" void network_native_tests();
extern "C" void network_benchmarks();
extern "C" void service_launch_tests();
extern "C" void user_service_tests();
#include <tunix.h>
#include <poll.h>
#include <tunix/futex_hash.hpp>
#include <tunix/service.h>
#include <tunix/device_manager.h>
#include <tunix/audio_protocol.h>
#include <tunix/network_service.h>
#include <tunix/network_context.h>
#if TUNIX_LX_WORKER_TEST
#include <time.h>
#include <tunix/network_management.h>
#include <tunix/mount_namespace.h>
#include <tunix/compatibility.h>
#endif
#if TUNIX_SELF_TESTS || TUNIX_GPU_SESSION_TEST
#include "gpu_qualification.hpp"
#endif
#include <tunix/ipc.h>
#include <sys/socket.h>
#include <tunix/input_service.h>
#include <tunix/seat.h>
#include <tunix/display_inventory.h>
#include <tunix/display_metadata.h>
#include <tunix/display_selection.h>
#include <tunix/power.h>
#include <tunix/process_info.h>
#include <tunix/workload.h>
#include <tunix/sync.h>
#include <tunix/terminal_service.h>
#include <stdio.h>
#include <stdlib.h>
#include <new>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <string.h>
#include "../services/supervisor.hpp"
#include "login.hpp"
#include "shutdown.hpp"
#if TUNIX_GPU_CONSOLE_TEST
#include "console_qualification.hpp"
#endif
#if TUNIX_WAYLAND_OUTPUT_TEST == 1
#include "../services/display/policy/qualification.hpp"
#endif
extern "C" void pthread_tests();
extern "C" void mount_namespace_tests();
extern "C" void mount_capability_tests();
int mount_fstab(bool boot);
int activate_fstab_root();
extern "C" void compatibility_service_tests();
extern "C" void service_stream_tests();
extern "C" void sync_tests();
extern "C" void atfork_tests();
extern "C" void capability_tests();
extern "C" void credential_tests();
extern "C" void ipc_tests();
extern "C" void ipc_rights_tests();
extern "C" void service_tests();
extern "C" void service_execution_tests();
extern "C" void shared_memory_tests();
extern "C" void stack_tests();
extern "C" void pshared_tests();
extern "C" void ring_tests();
extern "C" void sysv_semaphore_tests();
extern "C" void identity_tests();
extern "C" void terminal_control_tests();
extern "C" void terminal_direct_tests();
extern "C" void busybox_tests();
extern "C" void busybox_fat32_tests();
extern "C" void checked_copy_tests();
extern "C" void fast_clock_tests();
extern "C" void terminal_service_tests(pid_t*);
extern "C" void pty_tests();
extern "C" void login_identity_tests();
extern "C" void libc_string_tests();
extern "C" void libc_expansion_tests();
extern "C" void libc_io_tests();
extern "C" int tunix_libc_network_test();
extern "C" int tunix_network_runtime_test();
extern "C" int tunix_network_nic_queue_test();
extern "C" int tunix_network_internet_test();
extern "C" int tunix_network_udp_test();
extern "C" int tunix_network_tcp_test();
extern "C" int tunix_network_dns_wire_test();
extern "C" int tunix_network_dns_transaction_test();
extern "C" int tunix_network_dns_answer_test();
extern "C" int tunix_network_dns_pending_test();
extern "C" int tunix_network_dns_socket_test();
extern "C" int tunix_network_dns_owner_test();
extern "C" int tunix_network_dns_service_test();
extern "C" int tunix_network_dns_domains_test();
extern "C" int tunix_network_dhcp4_test();
extern "C" int tunix_network_ipv6_test();
extern "C" int tunix_network_dhcp6_test();
extern "C" void libc_random_spawn_tests();
extern "C" void libc_allocation_tests();
extern "C" void libc_stdio_tests();
extern "C" void libc_format_tests();
extern "C" void libc_scan_tests();
extern "C" void libc_jump_tests();
extern "C" void libc_sort_tests();
extern "C" void libc_posix_tests();
extern "C" void user_password_tests();
extern "C" void libc_itimer_tests();
extern "C" int tunix_libc_port_test();
extern "C" void libc_time_tests();
extern "C" void bash_tests();
extern "C" void libc_environment_tests();
extern "C" void resource_tests();
extern "C" void sysv_message_tests();
extern "C" void posix_queue_tests();
extern "C" void named_memory_tests();
extern "C" void tuning_tests();
extern "C" void vm_tests();
extern "C" void sysv_memory_tests();
extern "C" void wait_tests();
extern "C" void sync_benchmarks();
extern "C" void task_scale();
extern "C" void ipc_benchmarks();
extern "C" void service_benchmarks();

namespace {
void print(const char* text) {
    write(1, text, strlen(text));
}

#if TUNIX_ROOT_DISK
void restore_capability_profiles() {
    if (access("/var/lib/tpkg/installed.db", F_OK) || access("/usr/bin/capctl", X_OK))
        return;
    const auto child = fork();
    if (!child) {
        if (close_range(3, UINT32_MAX, 0) || chdir("/"))
            _exit(1);
        execl("/usr/bin/capctl", "capctl", "sync", static_cast<char*>(nullptr));
        _exit(1);
    }
    int status = 0;
    pid_t waited = -1;
    if (child > 0)
        do {
            waited = waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
    if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status))
        print("init: capability profile reconciliation failed; check capctl status\n");
}

pid_t start_daemon_supervisor() {
    char program[] = "/usr/bin/runsvdir";
    char service_directory[] = "/etc/service";
    if (access(program, X_OK) || access(service_directory, X_OK))
        return -1;

    // /run currently lives on the disk root. Keep Cronie's @reboot marker
    // across daemon restarts, and clear it once after mounting the boot view.
    if (unlink("/run/cron.reboot") < 0 && errno != ENOENT)
        perror("init: clear Cronie boot marker");

    const auto child = fork();
    if (child < 0) {
        perror("init: runsvdir fork");
        return -1;
    }
    if (!child) {
        // This is an ordinary disk executable. It inherits the network context
        // but no signed-role credentials or service management descriptors.
        if (close_range(3, UINT32_MAX, 0))
            _exit(1);
        const int input = open("/dev/null", O_RDONLY);
        if (input < 0 || setsid() < 0 || chdir("/") < 0 || dup2(input, STDIN_FILENO) < 0) {
            perror("init: runsvdir setup");
            _exit(1);
        }
        if (input != STDIN_FILENO)
            close(input);

        char path[] = "PATH=/usr/bin:/bin:/usr/sbin:/sbin";
        char* environment[]{path, nullptr};
        char* arguments[]{program, service_directory, nullptr};
        execve(program, arguments, environment);
        perror("init: runsvdir exec");
        _exit(1);
    }
    return child;
}
#endif

[[noreturn]] void fail(const char* test) {
    print("userspace: FAILED ");
    print(test);
    print("\n");
    _exit(255);
}

void check(bool condition, const char* test) {
    if (!condition)
        fail(test);
}

void delay(long nanoseconds) {
    const timespec duration{nanoseconds / 1000000000, nanoseconds % 1000000000};
    nanosleep(&duration, nullptr);
}

[[maybe_unused]] int collect(pid_t pid, int options = 0) {
    int status = 0;
    pid_t result;
    do {
        result = waitpid(pid, &status, options);
    } while (result < 0 && errno == EINTR);
    check(result == pid, "waitpid");
    return status;
}

#if TUNIX_SELF_TESTS
volatile int isolated = 123;
volatile int seen = 0;

void handler(int signo) {
    if (signo == SIGUSR1)
        seen = seen + 1;
}

volatile int nested = 0;

void recursive_handler(int) {
    nested = nested + 1;
    if (nested == 1)
        kill(getpid(), SIGUSR1);
}

void fork_tests() {
    auto* page = static_cast<volatile uint64_t*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(page != MAP_FAILED, "anonymous mmap");
    *page = 0x12345678;
    const auto parent = getpid();
    for (unsigned i = 0; i < 8; ++i) {
        const auto child = fork();
        check(child >= 0, "fork allocation");
        if (!child) {
            check(getpid() == gettid() && getppid() == parent, "fork identities");
            check(isolated == 123 && *page == 0x12345678, "fork initial memory");
            isolated = 456;
            *page = 0x87654321;
            _exit(42);
        }
        const auto status = collect(child);
        check(WIFEXITED(status) && WEXITSTATUS(status) == 42, "fork exit status");
        check(isolated == 123 && *page == 0x12345678, "COW isolation");
    }
    check(mprotect(const_cast<uint64_t*>(page), 4096, PROT_READ) == 0, "mprotect readonly");
    auto child = fork();
    if (!child) {
        *page = 99;
        _exit(1);
    }
    auto status = collect(child);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, "user write protection fault");
    check(mprotect(const_cast<uint64_t*>(page), 4096, PROT_READ | PROT_WRITE) == 0,
          "mprotect writable");
    *page = 9;
    check(*page == 9, "mprotect COW write fault");
    check(munmap(const_cast<uint64_t*>(page), 4096) == 0, "munmap");
    child = fork();
    if (!child) {
        asm volatile("ud2");
        _exit(1);
    }
    status = collect(child);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGILL, "user illegal instruction");
    child = fork();
    if (!child)
        _exit(13);
    check(waitpid(child, reinterpret_cast<int*>(1), 0) == -1 && errno == EFAULT,
          "wait invalid status");
    check(WEXITSTATUS(collect(child)) == 13, "EFAULT does not consume zombie");
    print("userspace: fork/COW/faults/wait passed\n");
}

extern "C" int user_state_test(uint64_t pattern, unsigned signo = 0);

struct CloneData {
    pid_t pid;
    volatile int ok;
};

int thread_main(void* pointer) {
    auto& data = *static_cast<CloneData*>(pointer);
    data.ok = getpid() == data.pid && gettid() != data.pid && errno == 0;
    errno = 33;
    if (!user_state_test(0x55667788))
        data.ok = 0;
    return 0;
}

void clone_tests() {
    auto* stack = static_cast<uint8_t*>(
        mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    auto* tls = static_cast<uintptr_t*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(stack != MAP_FAILED && tls != MAP_FAILED, "clone storage");
    tls[0] = reinterpret_cast<uintptr_t>(tls);
    uint32_t child_tid = UINT32_MAX;
    CloneData data{getpid(), 0};
    errno = 77;
    const auto tid = clone(
        thread_main, stack + 65536,
        TU_CLONE_VM | TU_CLONE_SIGHAND | TU_CLONE_THREAD | TU_CLONE_SETTLS |
            TU_CLONE_PARENT_SETTID | TU_CLONE_CHILD_SETTID | TU_CLONE_CHILD_CLEARTID,
        &data, reinterpret_cast<pid_t*>(&child_tid), tls, reinterpret_cast<pid_t*>(&child_tid));
    check(tid > 0 && tid != getpid(), "clone TID");
    const auto state = user_state_test(0x11223344);
    check(state, "user extended state");
    if (state == 3)
        print("userspace: AVX-512 state preservation passed\n");
    check(errno == 77, "parent TLS untouched by clone");
    while (__atomic_load_n(&child_tid, __ATOMIC_ACQUIRE)) {
        auto value = __atomic_load_n(&child_tid, __ATOMIC_ACQUIRE);
        if (value)
            futex(&child_tid, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, value, nullptr);
    }
    check(data.ok, "clone TLS and shared memory");
    // Arbitrary negative user GS must not confuse kernel entry ownership.
    check(tunix_syscall6(TU_ARCH_PRCTL, 0x1001, 0xfffff00000000000ull, 0, 0, 0, 0) == 0,
          "user GS base");
    check(getpid() == 1 && user_state_test(1234), "negative GS syscall/IRQ return");
    tunix_syscall6(TU_ARCH_PRCTL, 0x1001, 0, 0, 0, 0, 0);
    munmap(stack, 65536);
    munmap(tls, 4096);
    print("userspace: clone/TLS/SIMD/futex passed\n");
}

void vector_handler(int) {
    asm volatile("pxor %%xmm15, %%xmm15" : : : "xmm15");
}

void recover_fault(int signo, siginfo_t* info, void* pointer) {
    auto& context = *static_cast<ucontext_t*>(pointer);
    if (signo != SIGILL || info->si_addr != reinterpret_cast<void*>(context.rip))
        _exit(99);
    context.rip += 2;         // Skip the deliberately executed UD2 instruction.
    context.rflags |= 0x3000; // Sigreturn must strip the requested IOPL elevation.
}

void signal_tests() {
    struct sigaction action{};

    action.sa_handler = handler;
    action.sa_flags = SA_RESTART;
    check(sigaction(SIGUSR1, &action, nullptr) == 0, "sigaction");
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGKILL);
    check(sigprocmask(SIG_BLOCK, &mask, nullptr) == 0, "block signals");
    sigset_t actual;
    sigprocmask(SIG_SETMASK, nullptr, &actual);
    check(!sigismember(&actual, SIGKILL), "SIGKILL unmaskable");
    check(kill(getpid(), SIGUSR1) == 0 && seen == 0, "pending blocked signal");
    sigset_t pending;
    check(sigpending(&pending) == 0 && sigismember(&pending, SIGUSR1), "sigpending");
    check(sigprocmask(SIG_UNBLOCK, &mask, nullptr) == 0 && seen == 1, "signal delivery/sigreturn");
    auto child = fork();
    if (!child) {
        delay(10000000);
        kill(getppid(), SIGUSR1);
        delay(10000000);
        _exit(7);
    }
    check(WEXITSTATUS(collect(child)) == 7 && seen == 2, "SA_RESTART wait");
    action.sa_flags = 0;
    sigaction(SIGUSR1, &action, nullptr);
    child = fork();
    if (!child) {
        delay(10000000);
        kill(getppid(), SIGUSR1);
        delay(10000000);
        _exit(8);
    }
    int status;
    check(waitpid(child, &status, 0) == -1 && errno == EINTR, "wait EINTR");
    check(WEXITSTATUS(collect(child)) == 8, "wait after signal");
    sigprocmask(SIG_BLOCK, &mask, nullptr);
    sigset_t empty;
    sigemptyset(&empty);
    child = fork();
    if (!child) {
        delay(10000000);
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    check(sigsuspend(&empty) == -1 && errno == EINTR, "sigsuspend");
    sigprocmask(SIG_SETMASK, nullptr, &actual);
    check(sigismember(&actual, SIGUSR1), "sigsuspend restores mask");
    collect(child);
    sigprocmask(SIG_UNBLOCK, &mask, nullptr);
    action.sa_handler = recursive_handler;
    action.sa_flags = SA_NODEFER;
    sigaction(SIGUSR1, &action, nullptr);
    check(kill(getpid(), SIGUSR1) == 0 && nested == 2, "nested signal frames");
    action.sa_handler = SIG_DFL;
    action.sa_flags = 0;
    sigaction(SIGUSR1, &action, nullptr);
    child = fork();
    if (!child) {
        kill(getpid(), SIGSTOP);
        delay(20000000);
        _exit(9);
    }
    status = collect(child, WUNTRACED);
    check(WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP, "SIGSTOP wait status");
    check(kill(child, SIGCONT) == 0, "SIGCONT");
    status = collect(child, WCONTINUED);
    check(WIFCONTINUED(status), "continued wait status");
    check(WEXITSTATUS(collect(child)) == 9, "continued process exit");
    child = fork();
    if (!child) {
        for (;;)
            delay(100000000);
    }
    check(kill(child, SIGKILL) == 0, "SIGKILL");
    status = collect(child);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "killed process status");
    child = fork();
    if (!child)
        for (;;)
            asm volatile("pause" : : : "memory");
    delay(10000000);
    check(kill(child, SIGKILL) == 0, "CPU-bound remote SIGKILL");
    status = collect(child);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "CPU-bound signal delivery IPI");
    action.sa_handler = SIG_IGN;
    sigaction(SIGCHLD, &action, nullptr);
    child = fork();
    if (!child)
        _exit(3);
    check(waitpid(child, &status, 0) == -1 && errno == ECHILD, "SIGCHLD ignore autoreap");
    action.sa_handler = SIG_DFL;
    sigaction(SIGCHLD, &action, nullptr);
    // Change auto-reap policy after creating the child, including delayed
    // changes that encounter an already-published zombie. Concurrent exits
    // must also finish without periodic maintenance rescuing a missed scan.
    for (unsigned round = 0; round < 16; ++round) {
        child = fork();
        check(child >= 0, "autoreap policy race fork");
        if (!child)
            _exit(0);
        if (round & 1)
            delay(2000000);
        action.sa_handler = (round & 2) ? SIG_IGN : SIG_DFL;
        action.sa_flags = (round & 2) ? 0 : SA_NOCLDWAIT;
        check(!sigaction(SIGCHLD, &action, nullptr), "change autoreap policy");
        check(waitpid(child, &status, 0) == -1 && errno == ECHILD,
              "changed policy discards child status");
        action.sa_handler = SIG_DFL;
        action.sa_flags = 0;
        check(!sigaction(SIGCHLD, &action, nullptr), "restore child policy");
    }
    action.sa_handler = vector_handler;
    sigaction(SIGUSR2, &action, nullptr);
    check(user_state_test(0x1122334455, SIGUSR2), "signal SIMD state restoration");
    action.sa_handler = SIG_DFL;
    sigaction(SIGUSR2, &action, nullptr);
    child = fork();
    if (!child) {
        action.sa_sigaction = recover_fault;
        action.sa_flags = SA_SIGINFO;
        check(sigaction(SIGILL, &action, nullptr) == 0, "fault handler registration");
        asm volatile("ud2");
        uint64_t flags;
        asm volatile("pushfq; popq %0" : "=r"(flags));
        check(!(flags & 0x3000), "sigreturn privilege validation");
        _exit(11);
    }
    check(WEXITSTATUS(collect(child)) == 11, "recoverable fault/siginfo/ucontext");
    print("userspace: signals/masks/restart/stop/continue passed\n");
}

struct TestThread {
    uint8_t* stack = nullptr;
    uintptr_t* tls = nullptr;
    uint32_t tid = UINT32_MAX;

    void start(int (*function)(void*), void* argument) {
        stack = static_cast<uint8_t*>(
            mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        tls = static_cast<uintptr_t*>(
            mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        check(stack != MAP_FAILED && tls != MAP_FAILED, "thread fixture storage");
        tls[0] = reinterpret_cast<uintptr_t>(tls);
        check(clone(function, stack + 65536,
                    TU_CLONE_VM | TU_CLONE_THREAD | TU_CLONE_SIGHAND | TU_CLONE_SETTLS |
                        TU_CLONE_PARENT_SETTID | TU_CLONE_CHILD_SETTID | TU_CLONE_CHILD_CLEARTID,
                    argument, reinterpret_cast<pid_t*>(&tid), tls,
                    reinterpret_cast<pid_t*>(&tid)) > 0,
              "thread fixture clone");
    }

    void join() {
        while (auto value = __atomic_load_n(&tid, __ATOMIC_ACQUIRE))
            futex(&tid, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, value, nullptr);
        munmap(stack, 65536);
        munmap(tls, 4096);
    }
};

uint64_t monotonic_ns() {
    timespec value;
    check(clock_gettime(CLOCK_MONOTONIC, &value) == 0, "monotonic clock");
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

struct FutexProbe {
    uint32_t* word;
    uint32_t ready = 0, done = 0;
    int result = -2, error = 0;
    timespec deadline{};
};

int futex_probe(void* argument) {
    auto& probe = *static_cast<FutexProbe*>(argument);
    __atomic_store_n(&probe.ready, 1u, __ATOMIC_RELEASE);
    probe.result =
        futex(probe.word, TU_FUTEX_WAIT_MONOTONIC | TU_FUTEX_PRIVATE, 0, &probe.deadline);
    probe.error = errno;
    __atomic_store_n(&probe.done, 1u, __ATOMIC_RELEASE);
    return 0;
}

void futex_handler(int) {}

void futex_tests() {
    uint64_t capabilities = UINT64_MAX;
    check(tunix_wait_capabilities(&capabilities) == 0 &&
              !(capabilities & ~(uint64_t(TU_WAIT_MWAITX | TU_WAIT_WAITPKG))),
          "common hardware wait capability query");
    check(tunix_wait_capabilities(nullptr) == -1 && errno == EFAULT, "wait caps bad pointer");
    tunix_wait_info info{};
    check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0) &&
              info.version == 1 && info.bytes == sizeof(info) && info.features == capabilities &&
              info.cpus > 0 && !info.reserved,
          "versioned wait topology/rate query");
    check(tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, 0, 0, 0, 0, 0) == -EFAULT,
          "wait info bad pointer");
#if !TUNIX_PERF_TESTS
    tunix_futex_stats counters{};
    check(tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_FUTEX_STATS, uintptr_t(&counters), 0, 0, 0, 0) ==
              -ENOTSUP,
          "futex counters absent without instrumentation");
#endif

    timespec value;
    check(clock_gettime(-1, &value) == -1 && errno == EINVAL, "unsupported clock");
    check(clock_gettime(CLOCK_MONOTONIC, nullptr) == -1 && errno == EFAULT, "clock bad pointer");
    alignas(64) uint32_t words[1024]{};
    unsigned collision = 1;
    while (collision < 1024 && tunix::detail::futex_bucket(0, uintptr_t(words)) !=
                                   tunix::detail::futex_bucket(0, uintptr_t(words + collision)))
        ++collision;
    check(collision < 1024, "construct actual futex hash collision");
    timespec expired{};
    check(futex(words, TU_FUTEX_WAIT_MONOTONIC, 0, &expired) == -1 && errno == ETIMEDOUT,
          "expired absolute futex deadline");
    check(futex(words, TU_FUTEX_WAIT_MONOTONIC, 1, &expired) == -1 && errno == EAGAIN,
          "value mismatch precedes deadline");
    check(futex(words, TU_FUTEX_WAIT_MONOTONIC, 0, nullptr) == -1 && errno == EINVAL,
          "absolute wait requires deadline");
    timespec invalid{0, 1000000000};
    check(futex(words, TU_FUTEX_WAIT, 0, &invalid) == -1 && errno == EINVAL,
          "invalid futex duration");
    TestThread workers[8];
    FutexProbe probes[8];
    const auto until = monotonic_ns() + 5000000000ull;
    for (unsigned i = 0; i < 8; ++i) {
        probes[i].word = words + (i < 4 ? 0 : collision);
        probes[i].deadline = {int64_t(until / 1000000000), int64_t(until % 1000000000)};
        workers[i].start(futex_probe, &probes[i]);
    }
    for (auto& probe : probes)
        while (!__atomic_load_n(&probe.ready, __ATOMIC_ACQUIRE))
            sched_yield();
    check(futex(words, TU_FUTEX_WAKE, 0, nullptr) == 0, "zero futex wake");
    unsigned woke = 0;
    while (!woke && monotonic_ns() < until)
        woke += futex(words, TU_FUTEX_WAKE, 1, nullptr);
    check(woke == 1, "single targeted wake");
    unsigned complete = 0;
    do {
        complete = 0;
        for (unsigned i = 0; i < 4; ++i)
            complete += __atomic_load_n(&probes[i].done, __ATOMIC_ACQUIRE);
        sched_yield();
    } while (!complete && monotonic_ns() < until);
    check(complete == 1, "wake count respected");
    for (unsigned i = 4; i < 8; ++i)
        check(!__atomic_load_n(&probes[i].done, __ATOMIC_ACQUIRE), "hash collision isolation");
    while (woke < 4 && monotonic_ns() < until) {
        const auto count = futex(words, TU_FUTEX_WAKE, 4 - woke, nullptr);
        check(count >= 0, "wake remaining contenders");
        woke += count;
        sched_yield();
    }
    check(woke == 4, "all matching waiters notified");
    unsigned other = 0;
    while (other < 4 && monotonic_ns() < until) {
        const auto count = futex(words + collision, TU_FUTEX_WAKE, 4 - other, nullptr);
        check(count >= 0, "wake colliding contenders");
        other += count;
        sched_yield();
    }
    check(other == 4, "colliding waiters preserved");
    for (unsigned i = 0; i < 8; ++i) {
        workers[i].join();
        check(probes[i].result == 0, "futex notification result");
    }
    check(futex(words, TU_FUTEX_WAKE, 8, nullptr) == 0, "retired waiter removal");
    // Force wake/expiry competition. A counted notification must produce success;
    // a completed timeout must never consume a wake intended for another waiter.
    for (unsigned i = 0; i < 24; ++i) {
        const auto end = monotonic_ns() + 1000000;
        FutexProbe probe{words};
        probe.deadline = {int64_t(end / 1000000000), int64_t(end % 1000000000)};
        TestThread worker;
        worker.start(futex_probe, &probe);
        unsigned notified = 0;
        while (!__atomic_load_n(&probe.done, __ATOMIC_ACQUIRE)) {
            if (i & 1)
                notified += futex(words, TU_FUTEX_WAKE, 1, nullptr);
            sched_yield();
        }
        worker.join();
        check(notified <= 1 &&
                  (notified ? probe.result == 0 : probe.result == -1 && probe.error == ETIMEDOUT),
              "futex wake/timeout completion arbitration");
    }
    // Interrupt a parked waiter, then verify automatic syscall restarts preserve
    // an absolute deadline rather than extending it after every signal.
    for (unsigned restart = 0; restart < 2; ++restart) {
        struct sigaction action{}, previous{};

        action.sa_handler = futex_handler;
        action.sa_flags = restart ? SA_RESTART : 0;
        check(sigaction(SIGUSR1, &action, &previous) == 0, "futex signal handler");
        const auto end = monotonic_ns() + (restart ? 200000000 : 1000000000);
        FutexProbe probe{words};
        probe.deadline = {int64_t(end / 1000000000), int64_t(end % 1000000000)};
        TestThread worker;
        worker.start(futex_probe, &probe);
        while (!__atomic_load_n(&probe.done, __ATOMIC_ACQUIRE)) {
            if (__atomic_load_n(&probe.ready, __ATOMIC_ACQUIRE))
                tgkill(getpid(), __atomic_load_n(&worker.tid, __ATOMIC_ACQUIRE), SIGUSR1);
            delay(100000);
        }
        worker.join();
        check(probe.result == -1 && probe.error == (restart ? ETIMEDOUT : EINTR),
              "futex interrupt/restart result");
        check(sigaction(SIGUSR1, &previous, nullptr) == 0, "restore futex signal handler");
    }
    print("userspace: targeted futex/deadline/retirement tests passed\n");
}

extern "C" void user_shadow_bad_return();
extern "C" void user_shadow_bad_store();
extern "C" void user_shadow_bad_wrss();

void shadow_tests() {
    uint64_t status = 0;
    check(shadow_stack_status(&status) == 0 && status == TU_SHSTK_ENABLED,
          "shadow stack status API");
    uintptr_t ssp = 0;
    asm volatile("rdsspq %0" : "+r"(ssp));
    check(ssp != 0, "userspace shadow stack enabled");
    check(mprotect(reinterpret_cast<void*>(ssp & ~uintptr_t(4095)), 4096, PROT_READ | PROT_WRITE) ==
              -1,
          "shadow mprotect denied");
    check(munmap(reinterpret_cast<void*>(ssp & ~uintptr_t(4095)), 4096) == -1,
          "active shadow unmap denied");
    const int zero = open("/dev/zero", O_RDONLY);
    check(zero >= 0 && read(zero, reinterpret_cast<void*>(ssp), 8) == -1 && errno == EFAULT,
          "shadow copyout denied");
    close(zero);
    void (*const violations[])() = {user_shadow_bad_return, user_shadow_bad_store,
                                    user_shadow_bad_wrss};
    for (unsigned i = 0; i < 3; ++i) {
        const auto child = fork();
        check(child >= 0, "shadow violation fork");
        if (!child) {
            violations[i]();
            _exit(99);
        }
        const auto status = collect(child);
        check(WIFSIGNALED(status) && WTERMSIG(status) == (i == 2 ? SIGILL : SIGSEGV),
              "shadow hardware violation");
    }
    print("userspace: CET return/store/WRSS enforcement passed\n");
}

uint32_t pkru_read() {
    uint32_t value, unused;
    asm volatile("rdpkru" : "=a"(value), "=d"(unused) : "c"(0));
    return value;
}

void pkru_write(uint32_t value) {
    asm volatile("wrpkru" : : "a"(value), "c"(0), "d"(0) : "memory");
}

volatile unsigned pkru_depth = 0;

void pkru_handler(int) {
    check(pkru_read() == 0, "signal initial PKRU");
    pkru_write(1u << 28);
    pkru_depth = pkru_depth + 1;
    if (pkru_depth == 1) {
        raise(SIGUSR2);
        check(pkru_read() == (1u << 28), "nested signal PKRU restoration");
    }
    pkru_depth = pkru_depth - 1;
}

int pkru_worker(void* argument) {
    check(pkru_read() == (1u << 30), "clone PKRU inheritance");
    const auto value = uint32_t(reinterpret_cast<uintptr_t>(argument));
    pkru_write(value);
    for (unsigned i = 0; i < 128; ++i) {
        sched_yield();
        check(pkru_read() == value, "thread PKRU preservation");
    }
    return 0;
}

void protection_fault(int signo, siginfo_t* info, void*) {
    _exit(signo == SIGSEGV && info->si_code == TU_SEGV_PKERR ? 0 : 90);
}

void pkru_tests() {
    check(pkru_read() == 0, "initial PKRU");
    pkru_write(1u << 30);
    TestThread threads[4];
    for (unsigned i = 0; i < 4; ++i)
        threads[i].start(pkru_worker, reinterpret_cast<void*>(uintptr_t((i + 1) << 20)));
    for (auto& thread : threads)
        thread.join();
    check(pkru_read() == (1u << 30), "parent PKRU preservation");
    auto pid = fork();
    if (!pid)
        _exit(pkru_read() == (1u << 30) ? 0 : 1);
    check(WEXITSTATUS(collect(pid)) == 0, "fork PKRU inheritance");

    struct sigaction action{};

    action.sa_handler = pkru_handler;
    action.sa_flags = SA_NODEFER;
    check(sigaction(SIGUSR2, &action, nullptr) == 0, "PKRU signal registration");
    check(raise(SIGUSR2) == 0, "PKRU signal delivery");
    check(pkru_read() == (1u << 30), "signal PKRU restoration");
    action.sa_handler = SIG_DFL;
    sigaction(SIGUSR2, &action, nullptr);
    pkru_write(0);
    for (unsigned rights = 1; rights <= 2; ++rights) {
        pid = fork();
        check(pid >= 0, "PKU fault fork");
        if (!pid) {
            action.sa_sigaction = protection_fault;
            action.sa_flags = SA_SIGINFO;
            check(sigaction(SIGSEGV, &action, nullptr) == 0, "PKU fault handler");
            if (rights == 1) {
                asm volatile("wrpkru; movl (%3), %%eax"
                             : "+a"(rights)
                             : "c"(0), "d"(0), "r"(&isolated)
                             : "memory");
            } else {
                asm volatile("wrpkru; movl $1, (%3)"
                             :
                             : "a"(rights), "c"(0), "d"(0), "r"(&isolated)
                             : "memory");
            }
            pkru_write(0);
            _exit(99);
        }
        check(WEXITSTATUS(collect(pid)) == 0, "PKU hardware access/write fault and signal code");
    }
    print("userspace: PKRU thread/fork/signal preservation passed\n");
    print("userspace: PKU access/write enforcement passed\n");
}

struct Gate {
    uint32_t ready = 0, open = 0;
    pid_t tid = 0;
};

int region_worker(void*) {
    for (unsigned round = 0; round < 32; ++round) {
        auto* base = static_cast<uint8_t*>(
            mmap(nullptr, 5 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        check(base != MAP_FAILED, "concurrent region map");
        for (unsigned page = 0; page < 5; ++page) {
            check(base[page * 4096] == 0, "region zero fill");
            base[page * 4096] = uint8_t(round + page);
        }
        check(mprotect(base + 2 * 4096, 4096, PROT_READ) == 0, "region split protect");
        sched_yield();
        for (unsigned page = 0; page < 5; ++page) {
            check(base[page * 4096] == round + page, "region contents");
        }
        check(mprotect(base + 2 * 4096, 4096, PROT_READ | PROT_WRITE) == 0,
              "region coalescing protect");
        check(munmap(base + 2 * 4096, 4096) == 0, "region split unmap");
        // Release only our two surviving extents: another mmap may reuse the hole.
        check(munmap(base, 2 * 4096) == 0 && munmap(base + 3 * 4096, 2 * 4096) == 0,
              "region extent cleanup");
    }
    return 0;
}

void region_tests() {
    TestThread workers[4];
    for (auto& worker : workers) {
        worker.start(region_worker, nullptr);
    }
    for (auto& worker : workers) {
        worker.join();
    }
    print("userspace: concurrent VM region split/coalesce passed\n");
}

struct DemandProbe {
    uint64_t* pages;
    unsigned ready = 0;
    unsigned next = 0;
};

int demand_worker(void* pointer) {
    auto& probe = *static_cast<DemandProbe*>(pointer);
    const auto slot = __atomic_fetch_add(&probe.next, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&probe.ready, 1u, __ATOMIC_RELEASE);
    while (__atomic_load_n(&probe.ready, __ATOMIC_ACQUIRE) != 4)
        sched_yield();
    // Same-page faults race publication; neighboring pages race ancestor setup.
    // Each thread then writes a distinct word, avoiding a userspace data race.
    for (unsigned page = 0; page < 64; ++page) {
        auto* word = probe.pages + page * 512 + slot;
        check(*word == 0, "demand zero fill");
        *word = 0x123400 + slot;
    }
    return 0;
}

void demand_tests() {
    constexpr size_t bytes = 64 * 4096;
    auto* pages =
        static_cast<uint64_t*>(mmap(reinterpret_cast<void*>(0x400000000000ull), bytes,
                                    PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(pages != MAP_FAILED, "demand reservation");
    // Populate one page before fork and leave the others absent. The child must
    // handle concurrent COW and first-touch faults without changing the parent.
    pages[511] = 19;
    const auto child = fork();
    check(child >= 0, "demand fork");
    if (!child) {
        DemandProbe probe{pages};
        TestThread threads[4];
        for (auto& thread : threads)
            thread.start(demand_worker, &probe);
        for (auto& thread : threads)
            thread.join();
        for (unsigned page = 0; page < 64; ++page)
            for (unsigned slot = 0; slot < 4; ++slot)
                check(pages[page * 512 + slot] == 0x123400 + slot, "parallel fault data");
        _exit(0);
    }
    const auto status = collect(child);
    check(WIFEXITED(status) && !WEXITSTATUS(status), "parallel faults child");
    for (unsigned page = 0; page < 64; ++page)
        for (unsigned slot = 0; slot < 4; ++slot)
            check(pages[page * 512 + slot] == 0, "untouched fork page isolation");
    check(pages[511] == 19 && munmap(pages, bytes) == 0, "demand cleanup");
    print("userspace: parallel demand/COW faults passed\n");
}

int gated_thread(void* pointer) {
    auto& gate = *static_cast<Gate*>(pointer);
    gate.tid = gettid();
    __atomic_store_n(&gate.ready, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&gate.open, __ATOMIC_ACQUIRE))
        futex(&gate.open, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, nullptr);
    return 0;
}

int exec_thread(void*) {
    char name[] = "/bin/child", argument[] = "test", environment[] = "TUNIX_TEST=1";
    char* argv[] = {name, argument, nullptr};
    char* envp[] = {environment, nullptr};
    execve(name, argv, envp);
    fail("thread exec");
}

void lifecycle_tests() {
    Gate gate;
    TestThread thread;
    thread.start(gated_thread, &gate);
    while (!__atomic_load_n(&gate.ready, __ATOMIC_ACQUIRE))
        sched_yield();
    auto child = fork();
    if (!child) {
        check(getpid() == gettid() && tgkill(getpid(), gate.tid, 0) == -1,
              "multithreaded fork duplicates only caller");
        _exit(19);
    }
    check(WEXITSTATUS(collect(child)) == 19, "multithreaded fork");
    __atomic_store_n(&gate.open, 1u, __ATOMIC_RELEASE);
    futex(&gate.open, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, 1, nullptr);
    thread.join();
    child = fork();
    if (!child) {
        Gate blocked;
        TestThread sibling;
        sibling.start(gated_thread, &blocked);
        while (!__atomic_load_n(&blocked.ready, __ATOMIC_ACQUIRE))
            sched_yield();
        _exit(17); // Must wake and retire the blocked sibling too.
    }
    check(WEXITSTATUS(collect(child)) == 17, "exit_group retires siblings");
    child = fork();
    if (!child) {
        TestThread sibling;
        sibling.start(exec_thread, nullptr);
        exec_thread(nullptr); // Two competing execs must not deadlock.
    }
    check(WEXITSTATUS(collect(child)) == 42, "concurrent exec/nonleader identity");

    pid_t parents[6];
    for (auto& pid : parents) {
        pid = fork();
        check(pid >= 0, "parallel fork");
        if (!pid) {
            for (unsigned i = 0; i < 12; ++i) {
                const auto grandchild = fork();
                check(grandchild >= 0, "parallel nested fork");
                if (!grandchild)
                    _exit(23);
                check(WEXITSTATUS(collect(grandchild)) == 23, "parallel nested wait");
            }
            _exit(0);
        }
    }
    for (auto pid : parents)
        check(WEXITSTATUS(collect(pid)) == 0, "parallel parent wait");
    print("userspace: SMP lifecycle/fork/exit/exec stress passed\n");
}

void exec_tests() {
    auto child = fork();
    if (!child) {
        const auto fd = dup(1);
        check(fd == 3 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0, "exec descriptor setup");
        char name[] = "/bin/child", argument[] = "test", environment[] = "TUNIX_TEST=1";
        char* argv[] = {name, argument, nullptr};
        char* envp[] = {environment, nullptr};
        execve(name, argv, envp);
        fail("execve");
    }
    check(WEXITSTATUS(collect(child)) == 42, "exec replacement/argv/envp/CLOEXEC");
    print("userspace: exec/descriptor inheritance passed\n");
    print("userspace: dynamic PIE/TLS/RELRO passed\n");
}

int vfs_exec_child(void*) {
    check(chdir("/dev") == 0 && dup(3) == 6, "shared file table/independent cwd");
    return exec_thread(nullptr);
}

int cwd_racer(void*) {
    for (unsigned i = 0; i < 256; ++i)
        check(chdir(i & 1 ? "/" : "/dev") == 0, "concurrent cwd writer");
    return 0;
}

int filesystem_context_thread(void*) {
    check(umask(0071) == 0027, "thread shares creation mask");
    check(!chdir("/dev"), "thread shares filesystem cwd");
    return 0;
}

void filesystem_context_tests() {
    const auto saved = umask(0027);
    check(!chdir("/"), "filesystem context initial cwd");
    TestThread worker;
    worker.start(filesystem_context_thread, nullptr);
    worker.join();
    char cwd[64];
    check(getcwd(cwd, sizeof(cwd)) == cwd && !strcmp(cwd, "/dev"), "parent observes thread cwd");
    check(umask(0071) == 0071, "parent observes thread mask");

    const auto child = fork();
    check(child >= 0, "filesystem context fork");
    if (!child) {
        check(getcwd(cwd, sizeof(cwd)) == cwd && !strcmp(cwd, "/dev"), "fork inherits cwd");
        check(umask(0037) == 0071 && !chdir("/"), "fork independent filesystem context");
        char name[] = "/bin/child", mode[] = "filesystem-context";
        char* arguments[] = {name, mode, nullptr};
        char* environment[] = {nullptr};
        execve(name, arguments, environment);
        _exit(99);
    }
    check(WEXITSTATUS(collect(child)) == 0, "exec retains filesystem context");
    check(getcwd(cwd, sizeof(cwd)) == cwd && !strcmp(cwd, "/dev") && umask(saved) == 0071,
          "child context changes stay independent");
    check(!chdir("/"), "filesystem context restore");
    print("userspace: filesystem context thread/fork/exec ownership passed\n");
}

void vfs_tests() {
    // Shared-table coverage runs as an ordinary process. Authorized role
    // instances deliberately forbid CLONE_FILES into a separate process.
    const auto runner = fork();
    check(runner >= 0, "VFS ordinary process");
    if (runner) {
        check(WEXITSTATUS(collect(runner)) == 0, "VFS ordinary process completion");
        return;
    }
    filesystem_context_tests();
    mount_namespace_tests();
    mount_capability_tests();
    struct stat status;
    check(stat("/", &status) == 0 && S_ISDIR(status.st_mode), "root stat");
    check(stat("/dev/tty0", &status) == 0 && S_ISCHR(status.st_mode) && status.st_rdev,
          "devfs stat");
    check(stat("/missing", &status) == -1 && errno == ENOENT, "lookup ENOENT");
    check(open("/bin/init/", O_RDONLY) == -1 && errno == ENOTDIR, "trailing slash");
    check(open("/bin/init", O_WRONLY) == -1 && errno == EROFS, "immutable regular file");
    check(open("/dev", O_RDWR) == -1 && errno == EISDIR, "directory write rejection");
    check(open("/missing", O_CREAT | O_RDWR, 0600) == -1 && errno == EROFS, "creation unsupported");
    auto fd = open("/bin/init", O_RDONLY);
    check(fd == 3 && fstat(fd, &status) == 0 && status.st_size > 64, "regular open/stat");
    char bytes[4];
    check(read(fd, reinterpret_cast<void*>(1), 1) == -1 && errno == EFAULT, "file read EFAULT");
    check(read(fd, bytes, 4) == 4 && bytes[0] == 0x7f && bytes[1] == 'E',
          "regular contents/offset rollback");
    auto other = dup(fd);
    check(other == 4 && lseek(other, 0, SEEK_CUR) == 4, "dup shared offset");
    auto independent = open("/bin/init", O_RDONLY);
    check(independent == 5 && lseek(independent, 0, SEEK_CUR) == 0, "open independent offset");
    auto child = fork();
    if (!child) {
        check(read(fd, bytes, 1) == 1, "fork descriptor read");
        _exit(0);
    }
    check(child > 0 && WEXITSTATUS(collect(child)) == 0 && lseek(other, 0, SEEK_CUR) == 5,
          "fork shares open description");
    check(lseek(fd, -1, SEEK_SET) == -1 && errno == EINVAL, "negative seek");
    check(fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(other, F_GETFD) == 0,
          "fd flags independent");
    check(fcntl(fd, F_SETFL, O_NONBLOCK) == 0 && (fcntl(other, F_GETFL) & O_NONBLOCK),
          "status flags shared");
    auto* stack = static_cast<char*>(
        mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(stack != MAP_FAILED, "file clone stack");
    child = clone(vfs_exec_child, stack + 65536, int(TU_CLONE_FILES) | int(TU_SIGCHLD), nullptr,
                  nullptr, nullptr, nullptr);
    check(child > 0 && WEXITSTATUS(collect(child)) == 42, "CLONE_FILES exec unshare");
    check(fcntl(fd, F_GETFD) == FD_CLOEXEC && fcntl(6, F_GETFD) == 0,
          "shared table survives child exec");
    close(6);
    munmap(stack, 65536);
    char inherited_cwd[8];
    check(getcwd(inherited_cwd, sizeof(inherited_cwd)) && strlen(inherited_cwd) == 1,
          "CLONE_FILES does not share cwd");
    close(independent);
    close(other);
    close(fd);
    fd = open("/dev/zero", O_RDONLY);
    check(fd == 3 && read(fd, bytes, sizeof(bytes)) == 4 && !bytes[0] && !bytes[3], "zero device");
    check(read(fd, reinterpret_cast<void*>(1), 1) == -1 && errno == EFAULT, "zero checked copy");
    check(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE, "device seek");
    check(!isatty(fd) && errno == ENOTTY, "nonterminal ioctl");
    close(fd);
    fd = open("/dev/null", O_RDWR);
    check(read(fd, bytes, sizeof(bytes)) == 0 && write(fd, bytes, sizeof(bytes)) == 4,
          "null device");
    close(fd);
    fd = open("/dev", O_DIRECTORY | O_RDONLY);
    check(fd == 3, "directory open");
    other = openat(fd, "./../dev/zero", O_RDONLY | O_CLOEXEC);
    check(other == 4 && (fcntl(other, F_GETFD) & FD_CLOEXEC), "relative openat/mount crossing");
    close(other);
    other = openat(-999, "/dev/null", O_RDONLY);
    check(other == 4, "absolute openat ignores dirfd");
    close(other);
    check(read(fd, bytes, 1) == -1 && errno == EISDIR, "directory read");
    check(chdir("/dev") == 0, "chdir");
    char cwd[32];
    check(getcwd(cwd, sizeof(cwd)) == cwd && strlen(cwd) == 4 && cwd[1] == 'd', "getcwd");
    check(getcwd(cwd, 1) == nullptr && errno == ERANGE, "small getcwd");
    other = open("zero", O_RDONLY);
    check(other == 4, "cwd relative open");
    close(other);
    check(chdir("..") == 0 && fchdir(fd) == 0 && chdir("/") == 0, "fchdir/cwd restore");
    close(fd);
    auto* directory = opendir("/dev");
    check(directory != nullptr, "opendir");
    bool seen_console[TU_TERMINAL_VT_COUNT]{};
    unsigned consoles = 0, aliases = 0;
    constexpr const char* dev_aliases[]{"fd", "stdin", "stdout", "stderr"};
    errno = 0;
    while (auto* entry = readdir(directory)) {
        for (unsigned i = 0; i < 4; ++i)
            if (!strcmp(entry->d_name, dev_aliases[i]) && entry->d_type == (i ? DT_LNK : DT_DIR))
                aliases |= 1u << i;
        if (strncmp(entry->d_name, "tty", 3) || entry->d_name[3] < '0' || entry->d_name[3] > '9')
            continue;
        const auto* digit = entry->d_name + 3;
        unsigned index = 0;
        do {
            index = index * 10 + unsigned(*digit++ - '0');
        } while (index < TU_TERMINAL_VT_COUNT && *digit >= '0' && *digit <= '9');
        check(!*digit && index < TU_TERMINAL_VT_COUNT && entry->d_type == DT_CHR &&
                  !seen_console[index],
              "devfs console identity");
        seen_console[index] = true;
        ++consoles;
    }
    check(!errno && consoles == TU_TERMINAL_VT_COUNT && aliases == 15, "devfs enumeration");
    rewinddir(directory);
    check(readdir(directory)->d_name[0] == '.', "directory rewind");
    check(closedir(directory) == 0, "closedir");
    // Boundary paths use repeated separators to exercise the syscall copy and
    // native ABI limit independently of directory depth or backend contents.
    char long_path[TU_PATH_MAX + 1];
    for (unsigned i = 0; i < TU_PATH_MAX - 9; ++i)
        long_path[i] = '/';
    memcpy(long_path + TU_PATH_MAX - 9, "dev/null", 9);
    other = open(long_path, O_RDONLY);
    check(other >= 0 && close(other) == 0, "4095-byte pathname");
    for (unsigned i = 0; i < TU_PATH_MAX; ++i)
        long_path[i] = '/';
    long_path[TU_PATH_MAX] = 0;
    check(open(long_path, O_RDONLY) == -1 && errno == ENAMETOOLONG, "4096-byte pathname refusal");
    long_path[TU_NAME_MAX] = 0;
    memset(long_path, 'n', TU_NAME_MAX);
    check(open(long_path, O_RDONLY) == -1 && errno == ENOENT, "255-byte component accepted");
    long_path[TU_NAME_MAX] = 'n';
    long_path[TU_NAME_MAX + 1] = 0;
    check(open(long_path, O_RDONLY) == -1 && errno == ENAMETOOLONG, "256-byte component refusal");
    static_assert(sizeof(dirent::d_name) == TU_NAME_MAX + 1);
    for (unsigned i = 0; i < TU_PATH_MAX - 10; ++i)
        long_path[i] = '/';
    memcpy(long_path + TU_PATH_MAX - 10, "bin/child", 10);
    child = fork();
    check(child >= 0, "long exec fork");
    if (!child) {
        char name[] = "/bin/child", argument[] = "test", environment[] = "TUNIX_TEST=1";
        char* arguments[] = {name, argument, nullptr};
        char* environments[] = {environment, nullptr};
        execve(long_path, arguments, environments);
        _exit(99);
    }
    check(WEXITSTATUS(collect(child)) == 42, "4095-byte exec pathname");
    TestThread changing_cwd;
    changing_cwd.start(cwd_racer, nullptr);
    for (unsigned i = 0; i < 256; ++i) {
        check(getcwd(cwd, sizeof(cwd)) == cwd && (!strcmp(cwd, "/") || !strcmp(cwd, "/dev")),
              "owning cwd snapshot");
        const int fd = open("/dev/null", O_RDONLY);
        check(fd >= 0 && !close(fd), "path lookup during cwd changes");
    }
    changing_cwd.join();
    check(chdir("/") == 0, "cwd restored after concurrent writers");
    int descriptors[TU_OPEN_MAX - 3];
    for (auto& descriptor : descriptors) {
        descriptor = open("/dev/null", O_RDONLY);
        check(descriptor >= 3, "fill descriptors");
    }
    check(open("/dev/null", O_RDONLY) == -1 && errno == EMFILE, "descriptor exhaustion");
    for (auto descriptor : descriptors)
        close(descriptor);
    print("userspace: VFS/devfs/descriptors passed\n");
    _exit(0);
}

void irq_tests() {
    auto child = fork();
    if (!child) {
        const auto binding = irq_bind(TU_DEVICE_PIT, 0);
        check(binding > 0, "driver IRQ bind");
        check(device_write8(TU_DEVICE_PIT, 0x20, 1) == -1, "device port confinement");
        for (unsigned i = 0; i < 3; ++i) {
            check(device_write8(TU_DEVICE_PIT, 0x43, 0x30) == 0 &&
                      device_write8(TU_DEVICE_PIT, 0x40, 0xff) == 0 &&
                      device_write8(TU_DEVICE_PIT, 0x40, 0x1f) == 0,
                  "driver PIT programming");
            tunix_irq_event event;
            check(irq_wait(binding, &event) == 0, "driver IRQ wait");
            check(irq_ack(binding, event.sequence + 1) == -1 && errno == EINVAL, "stale IRQ ack");
            check(irq_ack(binding, event.sequence) == 0, "driver IRQ ack");
        }
        // The one-shot PIT is now idle: only SIGALRM can release this wait.
        struct sigaction timeout{};
        timeout.sa_handler = handler;
        check(!sigaction(SIGALRM, &timeout, nullptr), "driver timeout handler");
        const itimerval deadline{{0, 0}, {0, 20000}};
        check(!setitimer(ITIMER_REAL, &deadline, nullptr), "driver timeout arm");
        tunix_irq_event event;
        check(irq_wait(binding, &event) == -1 && errno == EINTR,
              "alarm interrupts driver IRQ wait");
        alarm(0);
        // Deliberately exit with ownership: the kernel must mask and drain it.
        _exit(0);
    }
    check(WEXITSTATUS(collect(child)) == 0, "driver daemon exit");
    const auto binding = irq_bind(TU_DEVICE_PIT, 0);
    check(binding > 0 && irq_unbind(binding) == 0, "driver ownership reclaimed");
    tunix_irq_event event;
    check(irq_wait(binding, &event) == -1 && errno == EBADF, "stale IRQ handle");
    print("userspace: hardware IRQ driver/wait/ack/exit passed\n");
}
#endif
}

#if (TUNIX_FAT32_TEST && !TUNIX_FAT32_WRITE_TEST) || (TUNIX_EXT2_TEST && !TUNIX_EXT2_WRITE_TEST)
#include <pthread.h>
#include <dirent.h>
static unsigned disk_seen[4096];

struct DiskReader {
    int fd;
    bool failed = false;
    unsigned count = 0;
};

static void* disk_reader(void* p) {
    auto& reader = *static_cast<DiskReader*>(p);
    for (;;) {
        uint32_t record;
        const auto bytes = read(reader.fd, &record, sizeof(record));
        if (!bytes)
            return nullptr;
        if (bytes != sizeof(record) || record >= 4096 ||
            __atomic_fetch_add(&disk_seen[record], 1u, __ATOMIC_RELAXED)) {
            reader.failed = true;
            return nullptr;
        }
        ++reader.count;
    }
}

#endif

#if TUNIX_FAT32_TEST && !TUNIX_FAT32_WRITE_TEST
static void fat32_tests() {
    int fd = open("/mnt/hello.txt", O_RDONLY);
    check(fd >= 0, "disk hello open");
    char bytes[128]{};
    check(read(fd, bytes, sizeof(bytes)) == 26 && !strcmp(bytes, "Hello from FAT32 on disk!\n"),
          "disk hello contents");
    check(lseek(fd, 0, SEEK_SET) == 0, "disk rewind");
    check(read(fd, reinterpret_cast<void*>(1), 4) == -1 && errno == EFAULT, "disk checked copy");
    check(lseek(fd, 0, SEEK_CUR) == 0, "disk failed-copy offset");
    check(close(fd) == 0, "disk close");
    struct stat a{}, b{};
    check(stat("/mnt/Long file name.txt", &a) == 0 && stat("/mnt/LONGFI~1.TXT", &b) == 0 &&
              a.st_ino == b.st_ino && a.st_dev == b.st_dev && (a.st_mode & 0777) == 0444,
          "disk alias identity/mode");
    fd = open("/mnt/caf\xc3\xa9.txt", O_RDONLY);
    check(fd >= 0 && close(fd) == 0, "disk UTF8 short name");
    fd = open("/mnt/snowman \xe2\x98\x83.txt", O_RDONLY);
    check(fd >= 0 && close(fd) == 0, "disk UTF8 long name");
    fd = open("/mnt/subdir/nested.txt", O_RDONLY);
    check(fd >= 0 && read(fd, bytes, sizeof(bytes)) == 17 && close(fd) == 0, "disk nested file");
    fd = open("/mnt/payload.bin", O_RDONLY);
    check(fd >= 0, "disk fragmented file");
    const off_t offsets[] = {8192, 123, 250000};
    for (off_t offset : offsets) {
        check(lseek(fd, offset, SEEK_SET) == offset &&
                  read(fd, bytes, sizeof(bytes)) == sizeof(bytes),
              "disk fragmented seek/read");
        for (unsigned i = 0; i < sizeof(bytes); ++i)
            check(uint8_t(bytes[i]) == uint8_t((offset + i) * 17 + (offset + i) / 251),
                  "disk fragmented contents");
    }
    check(close(fd) == 0, "disk fragmented close");
    check(open("/mnt/HELLO.TXT", O_WRONLY) == -1 && errno == EROFS, "disk write refusal");
    char* args[] = {const_cast<char*>("/mnt/HELLO.TXT"), nullptr};
    check(execve(args[0], args, nullptr) == -1 && errno == EACCES, "disk noexec");
    check(open("/mnt/hello.txt", O_RDONLY | O_TUNIX_IMAGE) == -1 && errno == EACCES,
          "FAT dependency snapshot denied");
    auto* directory = opendir("/mnt");
    check(directory, "disk directory");
    unsigned names = 0;
    while (auto* item = readdir(directory))
        if (strcmp(item->d_name, ".") && strcmp(item->d_name, ".."))
            ++names;
    check(names == 9, "disk enumeration");
    rewinddir(directory);
    auto* first = readdir(directory);
    check(first && !strcmp(first->d_name, "."), "disk directory rewind");
    check(closedir(directory) == 0, "disk directory close");
    fd = open("/mnt/records.bin", O_RDONLY);
    check(fd >= 0, "disk shared offset open");
    const auto duplicate = dup(fd);
    check(duplicate >= 0, "disk dup");
    DiskReader readers[2]{{fd}, {duplicate}};
    pthread_t workers[2];
    for (unsigned i = 0; i < 2; ++i)
        check(pthread_create(&workers[i], nullptr, disk_reader, &readers[i]) == 0,
              "disk reader create");
    for (unsigned i = 0; i < 2; ++i)
        check(pthread_join(workers[i], nullptr) == 0 && !readers[i].failed, "disk reader join");
    check(readers[0].count + readers[1].count == 4096, "disk record count");
    for (auto count : disk_seen)
        check(count == 1, "disk record exactly once");
    check(close(fd) == 0 && close(duplicate) == 0, "disk shared close");
    print(
        "userspace: FAT32 disk files, names, readonly policy and concurrent dup offsets passed\n");
}
#endif

#if TUNIX_DISK_EXEC_TEST
static void disk_exec_tests() {
    int fd = open("/mnt/hello", O_RDONLY);
    check(fd >= 0 && dup2(fd, 200) == 200 && dup2(fd, 201) == 201 &&
              !fcntl(201, F_SETFD, FD_CLOEXEC) && !close(fd),
          "disk exec descriptor setup");
    const char* programs[] = {"/mnt/disk-static", "/mnt/disk-dynamic", "/mnt/execute-only",
                              "/mnt/set-id", "/mnt/acl-exec"};
    for (const char* program : programs) {
        const auto child = fork();
        check(child >= 0, "disk exec fork");
        if (!child) {
            check(!setgid(1001) && !setuid(1001), "disk exec credentials");
            char* args[] = {const_cast<char*>(program), const_cast<char*>("disk-test"), nullptr};
            char* env[] = {const_cast<char*>("DISK=1"), nullptr};
            execve(program, args, env);
            check(false, "disk exec admission");
        }
        int status;
        check(waitpid(child, &status, 0) == child && !status, program);
    }
    const char* rejected[] = {"/mnt/denied", "/mnt/bad-interp", "/mnt/program"};
    for (const char* program : rejected) {
        char* args[] = {const_cast<char*>(program), nullptr};
        const int expected = !strcmp(program, "/mnt/denied")       ? int(EACCES)
                             : !strcmp(program, "/mnt/bad-interp") ? int(ENOENT)
                                                                   : int(ENOEXEC);
        check(execve(program, args, nullptr) == -1 && errno == expected, "disk exec rollback");
        check(fcntl(201, F_GETFD) == FD_CLOEXEC && getuid() == 0, "failed exec preserves state");
    }
    const auto child = fork();
    check(child >= 0, "ACL exec refusal fork");
    if (!child) {
        check(!setuid(1002), "ACL exec refusal credentials");
        char* args[] = {const_cast<char*>("/mnt/acl-exec"), nullptr};
        check(execve(args[0], args, nullptr) == -1 && errno == EACCES, "ACL execution denial");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status, "ACL exec refusal");
    // Snapshot descriptors keep normal open-description offsets across dup.
    fd = open("/lib/libdisk.so", O_RDONLY | O_TUNIX_IMAGE);
    unsigned char bytes[4];
    check(fd >= 0 && read(fd, bytes, 2) == 2 && bytes[0] == 0x7f && bytes[1] == 'E',
          "DSO snapshot read");
    int duplicate = dup(fd);
    check(duplicate >= 0 && read(duplicate, bytes, 2) == 2 && bytes[0] == 'L' && bytes[1] == 'F' &&
              !close(duplicate) && !close(fd),
          "DSO snapshot dup offset");
    check(open("/mnt/hello", O_TUNIX_IMAGE | O_WRONLY) == -1 && errno == EINVAL,
          "snapshot write refusal");
    close(200);
    close(201);
    print("userspace: disk static/dynamic exec, TLS, COW, permissions and rollback passed\n");
}
#if TUNIX_LX_WORKER_TEST
#include "linux_worker.inc"
#endif
#endif

#if TUNIX_EXT2_TEST && !TUNIX_EXT2_WRITE_TEST
#include <unistd.h>
#include <fcntl.h>
#include <tunix/capability.h>

static void ext2_tests() {
    char bytes[128]{};
    const char* paths[] = {"/mnt/hello", "/mnt/hard", "/mnt/relative", "/mnt/absolute",
                           "/mnt/longlink"};
    for (auto path : paths) {
        const int fd = open(path, O_RDONLY);
        check(fd >= 0 && read(fd, bytes, sizeof(bytes)) == 25 &&
                  !strcmp(bytes, "Hello from ext2 on disk!\n") && close(fd) == 0,
              "ext2 file/link read");
    }
    struct stat a{}, b{};
    check(stat("/mnt/hello", &a) == 0 && stat("/mnt/hard", &b) == 0 && a.st_ino == b.st_ino &&
              a.st_nlink == 2 && a.st_uid == 70000 && a.st_gid == 80000,
          "ext2 hard link stat");
    check(fstatat(AT_FDCWD, "/mnt/relative", &a, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(a.st_mode) &&
              a.st_size == 5,
          "ext2 nofollow stat");
    check(open("/mnt/relative", O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP,
          "ext2 nofollow open");
    check(open("/mnt/loop", O_RDONLY) == -1 && errno == ELOOP, "ext2 loop bound");
    check(open("/mnt/loop", O_RDONLY | O_CREAT | O_EXCL) == -1 && errno == EEXIST,
          "ext2 exclusive creation does not follow links");
    check(open("/mnt/hello", O_WRONLY) == -1 && errno == EROFS, "ext2 readonly");
    char* program_args[] = {const_cast<char*>("/mnt/program"), nullptr};
    check(execve(program_args[0], program_args, nullptr) == -1 && errno == ENOEXEC,
          "ext2 malformed executable rollback");
    int fd = open("/mnt/payload", O_RDONLY);
    check(fd >= 0, "ext2 payload");
    const off_t offsets[] = {0, 11000, 275000, 123, 1000000};
    for (auto offset : offsets) {
        check(lseek(fd, offset, SEEK_SET) == offset &&
                  read(fd, bytes, sizeof(bytes)) == sizeof(bytes),
              "ext2 indirect seek/read");
        for (unsigned i = 0; i < sizeof(bytes); ++i)
            check(uint8_t(bytes[i]) == uint8_t((offset + i) * 13 + (offset + i) / 257),
                  "ext2 payload bytes");
    }
    check(close(fd) == 0, "ext2 payload close");
    fd = open("/mnt/sparse", O_RDONLY);
    check(fd >= 0 && fstat(fd, &a) == 0 && a.st_blocks * 512 < a.st_size, "ext2 sparse metadata");
    check(lseek(fd, a.st_size - 128, SEEK_SET) == a.st_size - 128 && read(fd, bytes, 128) == 128,
          "ext2 triple indirect");
    for (char byte : bytes)
        check(!byte, "ext2 sparse data");
    check(close(fd) == 0, "ext2 sparse close");
    auto* directory = opendir("/mnt");
    check(directory, "ext2 opendir");
    bool found = false;
    while (auto* entry = readdir(directory))
        if (!strcmp(entry->d_name, "acl"))
            found = true;
    check(found && closedir(directory) == 0, "ext2 enumeration");

    // Kernel-owned ACL snapshots are shared by pathname search, open, access,
    // chdir and fchdir. Existing descriptors retain their admitted rights.
    const int inherited = open("/mnt/acl", O_RDONLY);
    const int searchfd = open("/mnt/search", O_RDONLY | O_DIRECTORY);
    check(inherited >= 0 && searchfd >= 0, "ext2 authority fixtures");
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        auto child = fork();
        check(child >= 0, "ext2 credential fork");
        if (!child) {
            gid_t groups[] = {3001};
            check(setgroups(scenario == 2 ? 1 : 0, groups) == 0 && setgid(4000) == 0,
                  "ext2 group setup");
            if (scenario == 3)
                check(setresuid(1002, 1001, 0) == 0, "ext2 real/effective IDs");
            else
                check(setuid(scenario == 0 ? 1001 : 1002) == 0, "ext2 uid setup");
            const bool allowed = scenario != 1;
            const int file = open("/mnt/acl", O_RDONLY);
            check(allowed ? file >= 0 : file == -1 && errno == EACCES, "ext2 ACL named user/group");
            if (file >= 0)
                close(file);
            check(access("/mnt/acl", R_OK) == (scenario == 0 || scenario == 2 ? 0 : -1),
                  "ext2 access real IDs");
            check(faccessat(AT_FDCWD, "/mnt/acl", R_OK, AT_EACCESS) == (allowed ? 0 : -1),
                  "ext2 effective access");
            const bool search = scenario == 0 || scenario == 3;
            check(chdir("/mnt/search") == (search ? 0 : -1), "ext2 ACL directory search");
            check(fchdir(searchfd) == (search ? 0 : -1), "ext2 ACL fchdir");
            const int nested = open("/mnt/search/file", O_RDONLY);
            check(search ? nested >= 0 : nested == -1 && errno == EACCES, "ext2 traversal search");
            if (nested >= 0)
                close(nested);
            check(lseek(inherited, 0, SEEK_SET) == 0 && read(inherited, bytes, sizeof(bytes)) > 0,
                  "ext2 admitted FD rights");
            _exit(0);
        }
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "ext2 credential child");
    }
    close(inherited);
    close(searchfd);
    const int base = open("/mnt", O_RDONLY | O_DIRECTORY);
    check(base >= 0, "ext2 capability base");
    auto child = fork();
    check(child >= 0, "ext2 capability fork");
    if (!child) {
        check(!tunix_cap_enter(), "ext2 capability enter");
        const int file = openat(base, "relative", O_RDONLY);
        check(file >= 0 && close(file) == 0, "ext2 confined relative link");
        check(openat(base, "absolute", O_RDONLY) == -1 && errno == EPERM,
              "ext2 absolute link escape");
        check(openat(base, "parent", O_RDONLY) == -1 && errno == EPERM, "ext2 parent link escape");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "ext2 capability child");
    close(base);
    fd = open("/mnt/records", O_RDONLY);
    check(fd >= 0, "ext2 records");
    const auto duplicate = dup(fd);
    check(duplicate >= 0, "ext2 duplicate");
    DiskReader readers[2]{{fd}, {duplicate}};
    pthread_t workers[2];
    for (unsigned i = 0; i < 2; ++i)
        check(!pthread_create(&workers[i], nullptr, disk_reader, &readers[i]),
              "ext2 concurrent reader");
    for (unsigned i = 0; i < 2; ++i)
        check(!pthread_join(workers[i], nullptr) && !readers[i].failed, "ext2 reader join");
    for (auto count : disk_seen)
        check(count == 1, "ext2 shared offset");
    close(fd);
    close(duplicate);
    print("userspace: ext2 disk files, ACL permissions and confined symlinks passed\n");
}
#endif

#if TUNIX_NIC_MULTI_TEST
extern "C" int network_udp_exec_test(const char*, const char*);
#endif
namespace {
// Throttle failing providers independently. A newly reaped child does not
// prove that the old DMA owner has retired. Restart always uses the retained
// scope, and a refused restart never falls back to another device index.
struct Retry {
    uint64_t after{}, previous{};
    unsigned delay{};

    bool due(service::Supervisor& child) {
        if (child.pid() > 0)
            return false;
        timespec ts{};
        if (clock_gettime(CLOCK_MONOTONIC, &ts))
            return false;
        const uint64_t now = uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
        if (now < after)
            return false;
        if (now - previous > 60000000000ull)
            delay = 0;
        previous = now;
        delay = delay == 0 ? 1 : delay < 16 ? delay * 2 : delay;
        after = now + 1000000000ull * delay;
        return true;
    }
};

class DriverSupervision {
    unsigned role_;
    const char* name_;
    service::Supervisor* drivers_ = nullptr;
    int32_t* scopes_ = nullptr;
    Retry* retry_ = nullptr;
    unsigned count_ = 0;
    int primary_ = -1;
    bool primary_restarted_ = false;
    uint32_t primary_features_ = 0;

public:
    DriverSupervision(unsigned role, const char* name) : role_(role), name_(name) {}

    ~DriverSupervision() {
        for (unsigned i = 0; i < count_; ++i)
            drivers_[i].~Supervisor();
        free(retry_);
        free(scopes_);
        free(drivers_);
    }

    void start() {
        const auto available = tunix_service_device_count(role_);
        if (available <= 0) {
            if (available < 0)
                dprintf(1, "init: %s inventory unavailable errno=%d\n", name_, errno);
            return;
        }
        drivers_ = static_cast<service::Supervisor*>(calloc(available, sizeof(*drivers_)));
        scopes_ = static_cast<int32_t*>(calloc(available, sizeof(*scopes_)));
        if (role_ == TU_ROLE_AUDIO_DRIVER)
            retry_ = static_cast<Retry*>(calloc(available, sizeof(Retry)));
        if (!drivers_ || !scopes_ || (role_ == TU_ROLE_AUDIO_DRIVER && !retry_)) {
            dprintf(1, "init: %s supervisor allocation failed\n", name_);
            return;
        }
        for (int index = 0; index < available; ++index) {
            auto* driver = new (&drivers_[count_]) service::Supervisor(role_);
            if (driver->start(5000, -1, index)) {
                const int error = errno;
                driver->~Supervisor();
                if (error == ECANCELED) {
                    dprintf(1, "init: %s driver %d of %d disabled by device policy\n", name_,
                            index + 1, available);
                    continue;
                }
                dprintf(1, "init: %s driver %d of %d failed to start errno=%d\n", name_, index + 1,
                        available, error);
                continue;
            }
#if TUNIX_SELF_TESTS || TUNIX_GPU_SESSION_TEST
            if (role_ == TU_ROLE_GPU)
                qualify_gpu_driver(*driver);
#endif
            scopes_[count_] = driver->scope();
            if (primary_ < 0 && (role_ != TU_ROLE_GPU || !tunix_display_bind_seat_features(
                                                             driver->scope(), &primary_features_)))
                primary_ = count_;
            ++count_;
        }
        if (count_)
            dprintf(1, "init: signed %s service ready; drivers=%u\n", name_, count_);
    }

    // The new output must be reclaimed by the private greeter during
    // recovery. A driver restart by itself never authorizes text fallback.
    static bool guarded_display() {
        tunix_seat_guard state{};
        return !tunix_seat_guard_control(TU_GUARD_INSPECT, &state) || errno != ENOENT;
    }

    bool recover_primary_display() {
        if (role_ != TU_ROLE_GPU || primary_ < 0)
            return false;
        if (!primary_restarted_) {
            primary_restarted_ = true;
            if (!drivers_[primary_].start(5000)) {
                scopes_[primary_] = drivers_[primary_].scope();
                uint32_t features;
                if (!tunix_display_bind_seat_features(scopes_[primary_], &features) &&
                    (guarded_display() || !tunix_rebind_display_terminal(scopes_[primary_]))) {
                    primary_features_ = features;
                    return true;
                }
            }
        }
        // A replacement can start successfully with its connector unplugged.
        // Try a surviving device when either restart or text enrollment fails.
        const int previous = primary_;
        primary_ = -1;
        for (unsigned i = 0; i < count_; ++i) {
            if (int(i) == previous || drivers_[i].pid() <= 0)
                continue;
            uint32_t features;
            if (tunix_display_bind_seat_features(scopes_[i], &features) ||
                (!guarded_display() && tunix_rebind_display_terminal(scopes_[i])))
                continue;
            primary_ = i;
            primary_features_ = features;
            primary_restarted_ = false;
            return true;
        }
        return false;
    }

#if TUNIX_GPU_CONSOLE_TEST
    void qualify_display_peers() {
        if (count_ < 2)
            return;
        unsigned renderers = 0;
        uint64_t previous = 0;
        for (unsigned i = 0; i < count_; ++i) {
            uint64_t renderer;
            check(verify_gpu_peer(scopes_[i], previous, renderer),
                  "exact render scope and allocation ownership");
            if (renderer) {
                ++renderers;
                previous = renderer;
            }
        }
        dprintf(1, "console-test: scoped display providers=%u renderers=%u\n", count_, renderers);
    }

    bool qualify_display_restart() {
        if (primary_ < 0 || drivers_[primary_].stop() || !recover_primary_display())
            return false;
        if (count_ > 1) {
            const int original = primary_;
            if (drivers_[primary_].stop() || !recover_primary_display() || primary_ == original)
                return false;
            print("console-test: terminal rebound to surviving GPU\n");
        }
        primary_restarted_ = false;
        return true;
    }
#endif

    int primary_scope() const {
        return primary_ >= 0 ? scopes_[primary_] : -1;
    }

    int start_display_policy() const {
        if (primary_ < 0) {
            errno = ENODEV;
            return -1;
        }
        if (!(primary_features_ & TU_DISPLAY_POLICY_SELECT))
            return tunix_start_display_policy(primary_scope());
        auto* live = static_cast<int32_t*>(calloc(count_, sizeof(int32_t)));
        if (!live)
            return -1;
        unsigned count = 0;
        live[count++] = primary_scope();
        for (unsigned i = 0; i < count_; ++i)
            if (int(i) != primary_ && drivers_[i].pid() > 0)
                live[count++] = scopes_[i];
        const auto pid = tunix_start_display_candidates(live, count);
        free(live);
        return pid;
    }

    tunix_network_launch_vector launch_input() const {
        return {TUNIX_NETWORK_LAUNCH_VECTOR_VERSION,
                sizeof(tunix_network_launch_vector),
                count_,
                0,
                count_ ? uintptr_t(scopes_) : 0,
                0};
    }

    void recover_sound() {
        if (!retry_)
            return;
        for (unsigned i = 0; i < count_; ++i) {
            if (!retry_[i].due(drivers_[i]))
                continue;
            if (!drivers_[i].start(1000)) {
                scopes_[i] = drivers_[i].scope();
                print("init: sound driver restarted\n");
            } else
                perror("init: restart sound driver");
        }
    }
#if TUNIX_AUDIO_TEST
    bool retire_sound(bool abrupt) {
        for (unsigned i = 0; i < count_; ++i) {
            const auto pid = drivers_[i].pid();
            if (abrupt && (pid <= 0 || kill(pid, SIGKILL)))
                return false;
            if (drivers_[i].stop())
                return false;
        }
        return true;
    }
#endif

    bool primary_exited(int pid) const {
        return primary_ >= 0 && drivers_[primary_].pid() == pid;
    }

    bool collected(int pid, int status) {
        for (unsigned i = 0; i < count_; ++i)
            if (drivers_[i].collected(pid, status))
                return true;
        return false;
    }

    void stop() {
        for (unsigned i = 0; i < count_; ++i)
            drivers_[i].request_stop();
        for (unsigned i = 0; i < count_; ++i)
            powerdown::child(drivers_[i].pid(), false);
    }
};
}

extern "C" int main(int argc, char** argv, char**) {
#if TUNIX_NIC_MULTI_TEST
    if (argc == 4 && !strcmp(argv[1], "--udp-context-exec"))
        return network_udp_exec_test(argv[2], argv[3]);
#endif
    check(argc == 1 && argv && getpid() == 1 && getppid() == 0 && gettid() == 1,
          "init identity/stack");
    check(tunix_service_role() == TU_ROLE_INIT, "controlled init role");
    print("Hello world from userspace (ring 3)!\n");
    const auto waits = tunix_sync_usable_waits();
    print(waits & TU_WAIT_MWAITX    ? "init: native wait backend=mwaitx\n"
          : waits & TU_WAIT_WAITPKG ? "init: native wait backend=waitpkg\n"
                                    : "init: native wait backend=unavailable (using fallback)\n");
#if TUNIX_ROOT_DISK
    const bool disk_root_active = activate_fstab_root() == 0;
    // An offline checker may require reboot before any service starts.
    if (tunix_power(TU_POWER_TAKE_REQUEST) > 0) {
        powerdown::users();
        powerdown::finish();
    }
    if (!disk_root_active)
        dprintf(2, "root: disk refused: %s; using embedded recovery\n", strerror(errno));
#else
    constexpr bool disk_root_active = false;
#endif
    service::Supervisor devices(TU_ROLE_DEVICE);
    auto start_devices = [&] {
        if (devices.start(5000)) {
            perror("init: device policy unavailable");
            return false;
        }
        print("init: signed device service ready\n");
        return true;
    };
    // Embedded process tests exercise the pristine descriptor table. They
    // launch the service after their fixtures. A disk boot applies selection
    // policy before any optional driver can start.
    const bool defer_devices = TUNIX_SELF_TESTS && !disk_root_active;
    bool policy_ready = !defer_devices && start_devices();
    DriverSupervision graphics(TU_ROLE_GPU, "GPU");
    if (defer_devices || policy_ready)
        graphics.start();
#ifdef TUNIX_RANDOM_UNSEEDED_TEST
    {
        char bytes[32]{};
        check(getrandom(bytes, sizeof(bytes), GRND_NONBLOCK) == -1 && errno == EAGAIN,
              "unseeded syscall refusal");
        const int fd = open("/dev/urandom", O_RDWR | O_NONBLOCK);
        check(fd >= 0 && read(fd, bytes, sizeof(bytes)) == -1 && errno == EAGAIN,
              "unseeded device refusal");
        check(write(fd, bytes, sizeof(bytes)) == sizeof(bytes), "untrusted seed write");
        pollfd descriptor{fd, POLLIN, 0};
        check(poll(&descriptor, 1, 0) == 0 &&
                  getrandom(bytes, sizeof(bytes), GRND_NONBLOCK) == -1 && errno == EAGAIN,
              "untrusted write cannot seed");
        struct sigaction action{};
        action.sa_handler = +[](int) {};
        check(!sigaction(SIGUSR1, &action, nullptr), "unseeded signal handler");
        const auto parent = getpid();
        const auto child = tunix_syscall6(TU_FORK, 0, 0, 0, 0, 0, 0);
        check(child >= 0, "unseeded raw fork");
        if (!child) {
            timespec delay{0, 10000000};
            nanosleep(&delay, nullptr);
            kill(parent, SIGUSR1);
            _exit(0);
        }
        check(getrandom(bytes, sizeof(bytes), 0) == -1 && errno == EINTR,
              "unseeded blocking read interruption");
        int status;
        check(waitpid(child, &status, 0) == child && !status, "unseeded child retirement");
        close(fd);
        print("userspace: unseeded random refusal, poll, write and signal tests passed\n");
        for (;;) {
            timespec delay{1, 0};
            nanosleep(&delay, nullptr);
        }
    }
#endif

#if TUNIX_SELF_TESTS || TUNIX_PROCESS_INFO_TEST
    {
        struct tunix_process_query query{};
        check(tunix_process_query(&query) == -1 && errno == EINVAL, "process query version");
        query.version = TU_PROCESS_INFO_VERSION;
        query.bytes = sizeof(query);
        query.pid = getpid();
        check(!tunix_process_query(&query) && query.count == 1, "process query self");
        struct tunix_system_info_v4 system{};
        system.version = 4;
        system.bytes = sizeof(system);
        check(!tunix_system_query_v4(&system) && system.online_cpus && system.page_bytes == 4096,
              "system observation");
        auto original = query.records[0];
        check(original.pid == getpid() && original.incarnation && original.threads &&
                  (original.valid & TU_PROCESS_TIME_VALID) && original.name[0],
              "process query identity and counters");
        for (unsigned spin = 0; spin < 1000000; ++spin)
            asm volatile("" ::: "memory");
        query.after = query.limit = 0;
        check(!tunix_process_query(&query) && query.count == 1 &&
                  query.records[0].scheduled_ns >= original.scheduled_ns,
              "process query monotonic time");
        query = {};
        query.version = 1;
        query.bytes = sizeof(query);
        uint64_t last = 0;
        do {
            check(!tunix_process_query(&query), "process enumeration");
            for (unsigned i = 0; i < query.count; ++i) {
                check(query.records[i].incarnation > last, "process continuation ordering");
                last = query.records[i].incarnation;
            }
        } while (query.count);
        int gate[2];
        check(!pipe(gate), "observation churn gate");
        pid_t observed_children[20];
        for (auto& pid : observed_children) {
            pid = fork();
            check(pid >= 0, "observation churn fork");
            if (!pid) {
                close(gate[1]);
                char byte;
                _exit(read(gate[0], &byte, 1) == 0 ? 0 : 1);
            }
        }
        close(gate[0]);
        query = {};
        query.version = 1;
        query.bytes = sizeof(query);
        unsigned seen = 0;
        do {
            check(!tunix_process_query(&query), "observation multi-batch");
            for (unsigned i = 0; i < query.count; ++i)
                for (auto pid : observed_children)
                    seen += query.records[i].pid == pid;
        } while (query.count);
        check(seen == 20, "observation complete continuation");
        struct tunix_process_query_v2 extended{};
        extended.version = 2;
        extended.bytes = sizeof(extended);
        seen = 0;
        do {
            check(!tunix_process_query_v2(&extended), "v2 multi-batch");
            for (unsigned i = 0; i < extended.count; ++i)
                for (auto pid : observed_children)
                    seen += extended.records[i].base.pid == pid;
        } while (extended.count);
        check(seen == 20, "v2 complete continuation");
        close(gate[1]);
        for (auto pid : observed_children) {
            int status;
            check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status),
                  "observation churn collection");
        }
        const auto child = fork();
        check(child >= 0, "process query fork");
        if (!child) {
            if (tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0))
                _exit(1);
            query = {};
            query.version = 1;
            query.bytes = sizeof(query);
            if (tunix_process_query(&query) != -1 || errno != EPERM)
                _exit(2);
            query.pid = getpid();
            _exit(!tunix_process_query(&query) && query.count == 1 ? 0 : 3);
        }
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
              "process query confinement");
        process_accounting_tests();
        print("userspace: process observation and production accounting passed\n");
    }
#endif
#if TUNIX_POWER_TEST
    check(tunix_power(0) == -1 && errno == EINVAL, "power invalid operation");
    check(tunix_syscall6(TU_POWER_CONTROL, TU_POWER_OFF, 1, 0, 0, 0, 0) == -TU_EINVAL,
          "power reserved argument");
    for (unsigned confined = 0; confined < 2; ++confined) {
        const auto child = fork();
        check(child >= 0, "power authority fork");
        if (!child) {
            for (unsigned operation = TU_POWER_TAKE_BUTTON; operation <= TU_POWER_FINISH;
                 ++operation)
                if (tunix_power(operation) != -1 || errno != EPERM)
                    _exit(5);
            if (confined) {
                if (tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0))
                    _exit(2);
            } else if (setuid(1000))
                _exit(3);
            const bool denied = tunix_power(TU_POWER_OFF) == -1 && errno == EPERM &&
                                tunix_power(TU_POWER_REBOOT) == -1 && errno == EPERM;
            _exit(denied ? 0 : 4);
        }
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
              "power authority denied");
    }
#if TUNIX_ROOT_DISK
    {
        const int fd = open("/tmp/power-orphan", O_CREAT | O_RDWR | O_TRUNC, 0600);
        check(fd >= 0 && write(fd, "held", 4) == 4 && !unlink("/tmp/power-orphan"),
              "power retained orphan setup");
        const auto holder = fork();
        check(holder >= 0, "power orphan holder");
        if (!holder) {
            // Retain the orphan even after TERM. The shutdown path must wait
            // for KILL and kernel descriptor retirement before marking clean.
            for (;;)
                delay(1000000000);
        }
        // The child inherits the already unlinked open file.
        check(kill(holder, SIGSTOP) == 0, "power orphan holder stop");
        int stopped = 0;
        check(waitpid(holder, &stopped, WUNTRACED) == holder && WIFSTOPPED(stopped),
              "power orphan holder parked");
        check(!close(fd), "power orphan release");
        const int persistent = open("/tmp/power-persist", O_CREAT | O_WRONLY | O_TRUNC, 0600);
        // Grow durably, then overwrite without fsync. Shutdown must drain any
        // remaining buffered data before committing the filesystem clean flag.
        check(persistent >= 0 && write(persistent, "stale persisted\n", 16) == 16 &&
                  pwrite(persistent, "power persisted\n", 16, 0) == 16 && !close(persistent),
              "power persistence setup");
        print("power-test: stopped process retains orphan; persistent data written\n");
    }
#endif
    print("power-test: invalid arguments and unprivileged/confined callers rejected\n");
#endif
    // Root selection is complete. Additional mounts precede services so each
    // service captures the intended filesystem view. Keep PID 1 alive on errors
    // and report the applied prefix for an administrator to repair explicitly.
    const bool filesystems_ready = (!TUNIX_ROOT_DISK || disk_root_active) && !mount_fstab(true);
    if (tunix_power(TU_POWER_TAKE_REQUEST) > 0) {
        powerdown::users();
        devices.stop();
        graphics.stop();
        powerdown::finish();
    }
    const bool embedded_console = disk_root_active && !filesystems_ready;
    if (!filesystems_ready)
        print(
            "init: required fstab mounts failed; optional services skipped, using recovery console\n");
    const int gpu_scope = graphics.primary_scope();
#if TUNIX_ROOT_DISK && TUNIX_WAYLAND_OUTPUT_TEST == 0
    pid_t display_policy = -1;
    bool recover_display = false;
    uint64_t display_retry_at = 0;
#endif
#if TUNIX_WAYLAND_OUTPUT_TEST == 1
    qualify_wayland_output(gpu_scope);
#endif
    auto terminal_pid = gpu_scope >= 0 ? tunix_start_display_terminal(gpu_scope)
                                       : tunix_service_start(TU_ROLE_TERMINAL);
    if (terminal_pid < 0 && gpu_scope >= 0)
        terminal_pid = tunix_service_start(TU_ROLE_TERMINAL);
    check(terminal_pid > 0, "terminal service launch");
    unsigned terminal_wait = 0;
    while (tunix_terminal_service(TU_TERMINAL_STATUS, nullptr) == 0 && terminal_wait++ < 500)
        delay(10000000);
    check(tunix_terminal_service(TU_TERMINAL_STATUS, nullptr) == 1, "terminal service readiness");
    // libc initialized before the terminal worker existed, so its initial
    // isatty probe could not query termios. Init's fixed console stdout can now
    // use line buffering; test/service diagnostics must not wait for exit.
    check(!setvbuf(stdout, nullptr, _IOLBF, BUFSIZ), "init console buffering");
    print("init: signed terminal service ready\n");
#if TUNIX_PROCESS_INFO_TEST
    workload_runtime_tests();
#endif
#if TUNIX_GPU_CONSOLE_TEST
    check(tunix_rebind_display_terminal(gpu_scope) < 0 && errno == EBUSY,
          "GPU live session retained");
    graphics.qualify_display_peers();
    check(paint_restart_signature(), "GPU retained text");
    check(graphics.qualify_display_restart(), "GPU terminal restart and repaint");
    print("console-test: replacement GPU repainted terminal\n");
    delay(2000000000); // Qualification host captures the retained pixels through QMP.
    check(qualify_console_scroll(terminal_pid), "GPU scroll CPU sample");
    check(qualify_console_timings(), "equal-size timing selection and stale rejection");
    check(qualify_console_resize(), "GPU VT resize and PTY independence");
    print("console-test: VT resize, foreground SIGWINCH and independent PTY passed\n");
#endif
    check(tunix_input_service(TU_INPUT_BIND, nullptr) == -1 && errno == EPERM,
          "init cannot consume raw input");
    auto input_pid = tunix_service_start(TU_ROLE_INPUT);
    check(input_pid > 0, "input service launch");
    const auto input_ready = [&] {
        unsigned attempts = 0;
        while (tunix_input_service(TU_INPUT_STATUS, nullptr) == 0 && attempts++ < 500)
            delay(10000000);
        check(tunix_input_service(TU_INPUT_STATUS, nullptr) == 1, "input service link readiness");
#if TUNIX_USB_RUNTIME_TEST
        int status;
        check(waitpid(input_pid, &status, WUNTRACED) == input_pid && WIFSTOPPED(status) &&
                  WSTOPSIG(status) == SIGSTOP,
              "input service completed fork probe");
        check(kill(input_pid, SIGCONT) == 0, "input service resume");
#endif
    };
    input_ready();
#if TUNIX_WAYLAND_OUTPUT_TEST >= 2
    if (gpu_scope >= 0) {
        const auto display = tunix_start_display_policy(gpu_scope);
        int status = 0;
        if (display <= 0 || waitpid(display, &status, 0) != display || !WIFEXITED(status) ||
            WEXITSTATUS(status)) {
            dprintf(2, "init: display policy qualification failed (pid=%d, status=%x, errno=%d)\n",
                    display, status, errno);
            // The policy owner may have stopped with the input route paused.
            // A successful rebind or the existing live terminal acknowledges
            // that the text VT can accept input again.
            if (!tunix_rebind_display_terminal(gpu_scope) || errno == EBUSY)
                tunix_seat_control(TU_SEAT_TEXT, 0);
        }
    }
#elif TUNIX_ROOT_DISK && TUNIX_WAYLAND_OUTPUT_TEST == 0
    if (gpu_scope >= 0 && !access("/usr/bin/startwayland", X_OK)) {
        display_policy = graphics.start_display_policy();
        if (display_policy < 0)
            perror("init: start display-srv");
    }
#endif
#if TUNIX_USB_RUNTIME_TEST
    struct tunix_workload_sample old_input{};
    old_input.version = TUNIX_WORKLOAD_VERSION;
    old_input.size = sizeof(old_input);
    old_input.pid = input_pid;
    check(!tunix_workload_sample(&old_input) && old_input.kind == TU_WORKLOAD_SERVICE &&
              old_input.service_role == TU_ROLE_INPUT,
          "input launch workload identity");
    check(kill(input_pid, SIGKILL) == 0, "input service retirement");
    int input_status;
    check(waitpid(input_pid, &input_status, 0) == input_pid && WIFSIGNALED(input_status),
          "input service retired status");
    check(tunix_input_service(TU_INPUT_STATUS, nullptr) == 0, "input link closed on peer exit");
    // waitpid can precede the reaper's final process-pin release. The role
    // ceiling deliberately retains that charge until actual reclamation.
    input_pid = -1;
    for (unsigned attempt = 0; attempt < 500; ++attempt) {
        input_pid = tunix_service_start(TU_ROLE_INPUT);
        if (input_pid > 0)
            break;
        check(errno == EAGAIN, "input service replacement admission");
        delay(1000000);
    }
    check(input_pid > 0, "input service replacement");
    input_ready();
    struct tunix_workload_sample new_input{};
    new_input.version = TUNIX_WORKLOAD_VERSION;
    new_input.size = sizeof(new_input);
    new_input.pid = input_pid;
    check(!tunix_workload_sample(&new_input) && new_input.kind == TU_WORKLOAD_SERVICE &&
              new_input.service_role == TU_ROLE_INPUT && new_input.identity != old_input.identity &&
              new_input.parent == old_input.parent,
          "input replacement workload identity");
    print("input-test: peer retirement and fresh service enrollment passed\n");
#endif
#if TUNIX_ROOT_DISK
#if TUNIX_USER_TEST
    if (disk_root_active && filesystems_ready)
        user_service_tests();
#endif
#if TUNIX_ROOT_BOOT_TEST
    if (disk_root_active && filesystems_ready) {
        auto child = fork();
        check(child >= 0, "root demo fork");
        if (!child) {
            const char* args[]{"root-demo", nullptr};
            execve("/bin/root-demo", const_cast<char* const*>(args), nullptr);
            _exit(127);
        }
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
              "root demo");
    }
#endif
    if (!disk_root_active) {
#endif
#if TUNIX_FAT32_WRITE_TEST
        extern void fat32_write_tests();
        fat32_write_tests();
#if TUNIX_BUSYBOX
        busybox_fat32_tests();
#endif
#elif TUNIX_FAT32_TEST
    fat32_tests();
#endif
#if TUNIX_EXT2_WRITE_TEST
        extern void filesystem_tests();
        filesystem_tests();
#elif TUNIX_EXT2_TEST
    ext2_tests();
#endif
#if TUNIX_DISK_EXEC_TEST && !TUNIX_LX_WORKER_TEST
        disk_exec_tests();
#endif
#if TUNIX_NIC_LAB || TUNIX_NIC_BOOT_TEST
        nic_tests();
#elif TUNIX_IOMMU_USER_LAB
    device_tests();
#endif
#if TUNIX_TASK_SCALE_COUNT
        task_scale();
#endif
#if TUNIX_SHARED_RESIZE_TEST && !TUNIX_SELF_TESTS
        named_memory_tests();
#endif
#if TUNIX_SELF_TESTS
        check(write(1, reinterpret_cast<void*>(0xffff800000000000ull), 8) == -1 && errno == EFAULT,
              "kernel pointer rejection");
        check(tunix_syscall6(9999, 0, 0, 0, 0, 0, 0) == -ENOSYS, "unknown syscall");
        tuning_tests();
        vm_tests();
        libc_string_tests();
        libc_expansion_tests();
        libc_io_tests();
        check(!tunix_libc_network_test(), "network libc helpers");
        check(!tunix_network_runtime_test(), "network runtime foundations");
        check(!tunix_network_nic_queue_test(), "network NIC queue foundations");
        check(!tunix_network_internet_test(), "network Internet primitives");
        check(!tunix_network_udp_test(), "network UDP foundations");
        check(!tunix_network_tcp_test(), "network TCP foundations");
        check(!tunix_network_dns_wire_test(), "network DNS wire foundations");
        check(!tunix_network_dns_transaction_test(), "network DNS transactions");
        check(!tunix_network_dns_answer_test(), "network DNS answer ownership and cache");
        check(!tunix_network_dns_pending_test(), "network DNS pending lookups");
        check(!tunix_network_dns_socket_test(), "network DNS native socket adapter");
        check(!tunix_network_dns_owner_test(), "network DNS owner coordinator");
        check(!tunix_network_dns_service_test(), "network DNS service descriptors");
        check(!tunix_network_dns_domains_test(), "network DNS domain policy primitives");
        check(!tunix_network_dhcp4_test(), "network DHCPv4 wire and lease primitives");
        check(!tunix_network_ipv6_test(), "network IPv6 primitives");
        check(!tunix_network_dhcp6_test(), "network DHCPv6 primitives");
        libc_random_spawn_tests();
        libc_allocation_tests();
        libc_stdio_tests();
        libc_format_tests();
        libc_scan_tests();
        libc_jump_tests();
        libc_sort_tests();
        libc_posix_tests();
        user_password_tests();
        libc_itimer_tests();
        if (tunix_libc_port_test()) {
            puts("userspace: FAILED native port libc helpers");
            _exit(104);
        }
        puts("userspace: native port libc helpers passed");
        libc_time_tests();
        libc_environment_tests();
        fork_tests();
        service_launch_tests();
        clone_tests();
        futex_tests();
        shadow_tests();
        pkru_tests();
        region_tests();
        demand_tests();
        signal_tests();
        exec_tests();
        lifecycle_tests();
        irq_tests();
        credential_tests();
        capability_tests();
        vfs_tests();
        ipc_tests();
        ipc_rights_tests();
        service_tests();
        service_execution_tests();
        shared_memory_tests();
        pshared_tests();
        ring_tests();
        sysv_semaphore_tests();
        identity_tests();
        checked_copy_tests();
        fast_clock_tests();
        terminal_control_tests();
        terminal_direct_tests();
        terminal_service_tests(&terminal_pid);
        pty_tests();
        login_identity_tests();
        stack_tests();
        resource_tests();
        sysv_message_tests();
        posix_queue_tests();
        named_memory_tests();
        sysv_memory_tests();
        pthread_tests();
        sync_tests();
        atfork_tests();
        wait_tests();
#if TUNIX_BUSYBOX
        busybox_tests();
#endif
#if TUNIX_BASH
        bash_tests();
#endif
        print("tunix: userspace process and IRQ tests passed\n");
#endif
#if TUNIX_PERF_TESTS
#if TUNIX_NETWORK_BENCHMARK
        network_benchmarks();
#elif TUNIX_SERVICE_BENCHMARK
        service_benchmarks();
#elif TUNIX_IPC_BENCHMARK
        ipc_benchmarks();
#else
        sync_benchmarks();
#endif
#endif
#if TUNIX_SERVICE_DEMO
        const auto demo = fork();
        check(demo >= 0, "service demo fork");
        if (!demo) {
            char name[] = "/bin/service-demo";
            char* arguments[] = {name, nullptr};
            execve(name, arguments, nullptr);
            fail("service demo exec");
        }
        const int demo_status = collect(demo);
        check(WIFEXITED(demo_status) && !WEXITSTATUS(demo_status), "service demo exit status");
        print("init: service demo exited cleanly\n");
#endif
#if TUNIX_ROOT_DISK
    }
#endif
    if (defer_devices)
        policy_ready = start_devices();
    // Init retains the supervisor and its private connection directory. A
    // missing/refused device is optional; a failed launch does not stop the shell.
#if TUNIX_N100_NIC_TEST
    nic_native_tests();
#endif
    DriverSupervision nics(TU_ROLE_NIC, "NIC");
#if !TUNIX_IOMMU_USER_LAB
    if (filesystems_ready && policy_ready)
        nics.start();
#endif
    // Preserve the raw Ethernet directory alias for the first NIC. Normal
    // applications inherit the independently selected socket context.
    const int primary_nic = nics.primary_scope();
    const bool nic_running = primary_nic >= 0;
    // Socket use inherits the selected incarnation; configuration authority is
    // opened separately by root tools. No raw NIC or supervisor handle is needed
    // by ordinary socket applications, including on a loopback-only system.
    tunix_service_launch network{-1, -1, -1, -1, 0, 0, 0};
    bool network_running = false;
#if !TUNIX_NIC_BOOT_TEST && !TUNIX_NETWORK_BENCHMARK
    const auto network_input = nics.launch_input();
    if (filesystems_ready && !tunix_service_start_network_vector(&network_input, &network)) {
        pollfd ready{network.ready, POLLIN, 0};
        char marker = 0;
        network_running = poll(&ready, 1, 10000) == 1 && read(network.ready, &marker, 1) == 1 &&
                          marker == 1 && !tunix_network_context(network.scope);
        close(network.ready);
        network.ready = -1;
        if (!network_running) {
            kill(network.pid, SIGKILL);
            int status;
            (void)waitpid(network.pid, &status, 0);
            close(network.scope);
            close(network.stop);
            network.scope = network.stop = -1;
            print("init: network startup failed; no automatic restart\n");
        } else {
            bool configured = true;
            // Apply optional provider tuning before interface/autoconfiguration work.
            // This helper owns filesystem I/O; packet workers never read config files.
            if (!access("/etc/network/network-srv.conf", R_OK)) {
                const auto tuner = fork();
                if (!tuner) {
                    char command[] = "sysctl", load[] = "-p";
                    char* arguments[]{command, load, nullptr};
                    execve("/recovery/bin/sysctl", arguments, nullptr);
                    _exit(127);
                }
                int status = 0;
                if (tuner <= 0 || waitpid(tuner, &status, 0) != tuner || !WIFEXITED(status) ||
                    WEXITSTATUS(status))
                    print("init: network tuning failed; defaults/partial values retained\n");
            }
            if (!access("/etc/network/resolver.conf", R_OK)) {
                const auto loader = fork();
                if (!loader) {
                    char name[] = "ip", dns[] = "dns", load[] = "load";
                    char* arguments[]{name, dns, load, nullptr};
                    execve("/recovery/bin/ip", arguments, nullptr);
                    _exit(127);
                }
                int status = 0;
                if (loader <= 0 || waitpid(loader, &status, 0) != loader || !WIFEXITED(status) ||
                    WEXITSTATUS(status))
                    print("init: DNS policy failed; previous snapshot retained\n");
            }
            const bool has_policy = !access("/etc/network/interfaces", R_OK);
            if (has_policy) {
                const auto configure = fork();
                if (!configure) {
                    char command[] = "ifup", all[] = "-a";
                    char* arguments[]{command, all, nullptr};
                    execve("/recovery/bin/ifup", arguments, nullptr);
                    _exit(127);
                }
                int status = 0;
                configured = configure > 0 && waitpid(configure, &status, 0) == configure &&
                             WIFEXITED(status) && !WEXITSTATUS(status);
            } else
                print("init: no interfaces file; loopback only, physical links unconfigured\n");
            print(
                configured
                    ? (has_policy ? "init: network context ready; interface policy applied\n"
                                  : "init: network context ready; loopback only\n")
                    : "init: network configuration failed; inspect with ip, no automatic retry\n");
        }
    } else if (filesystems_ready)
        printf("init: network launch failed errno=%d\n", errno);
#endif
#if TUNIX_N100_NIC_TEST
    network_native_tests();
#endif
#if TUNIX_STREAM_TEST
    service_stream_tests();
#endif
#if TUNIX_COMPAT_TEST
    compatibility_service_tests();
#endif
    service::Supervisor audio(TU_ROLE_AUDIO);
    Retry retry_audio;
    auto start_audio = [&] {
        if (audio.start(5000)) {
            perror("init: audio unavailable");
            return false;
        }
        print("init: signed audio service ready\n");
        return true;
    };
    DriverSupervision sound(TU_ROLE_AUDIO_DRIVER, "sound");
    service::Supervisor usb_sound(TU_ROLE_USB_AUDIO_DRIVER);
    Retry retry_usb_sound;
    auto start_usb_sound = [&] {
        if (TUNIX_USB_BOOT && usb_sound.start(5000))
            perror("init: USB audio unavailable");
    };
    bool sound_discovered = false;
    auto discover_sound = [&] {
        if (!sound_discovered) {
            sound.start();
            start_usb_sound();
            sound_discovered = true;
        }
    };
    if (start_audio())
        discover_sound();
#if TUNIX_AUDIO_TEST
    const bool driver_loss = !strcmp(TUNIX_AUDIO_FIXTURE, "driver-loss");
    const bool recover = driver_loss || !strcmp(TUNIX_AUDIO_FIXTURE, "recovery");
    int sync[2]{-1, -1};
    const auto audio_test = recover && socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sync) ? -1 : fork();
    if (!audio_test) {
        if (recover && dup2(sync[1], 3) < 0)
            _exit(126);
        close_range(recover ? 4 : 3, UINT32_MAX, 0);
        char tool[] = "/bin/audioctl", verb[] = "test", method[] = TUNIX_AUDIO_FIXTURE;
        char* arguments[] = {tool, verb, method, nullptr};
        if (!strcmp(method, "applications")) {
            char app[] = "/usr/bin/audio-qualification";
            char* args[] = {app, nullptr};
            execve(app, args, nullptr);
        } else {
            execve(tool, arguments, nullptr);
        }
        perror("init: exec audio test");
        _exit(127);
    }
    if (recover && sync[0] >= 0) {
        close(sync[1]);
        pollfd ready{sync[0], POLLIN, 0};
        char byte;
        // USB Audio has a bus-class supervisor separate from the PCI
        // inventory. Exercise the same lost-writer contract on either bus.
        auto retire = [&] {
            auto& victim = driver_loss ? usb_sound : audio;
            if (victim.pid() > 0 && kill(victim.pid(), SIGKILL))
                return false;
            if (!driver_loss && audio.stop())
                return false;
            return !usb_sound.stop() && sound.retire_sound(driver_loss);
        };
        if (audio_test > 0 && poll(&ready, 1, 6000) == 1 && recv(sync[0], &byte, 1, 0) == 1 &&
            byte == 'R' && audio.pid() > 0 && retire() && (driver_loss || start_audio())) {
            sound.recover_sound();
            start_usb_sound();
            send(sync[0], "R", 1, MSG_NOSIGNAL);
        }
        close(sync[0]);
    }
    int audio_status = 0;
    if (audio_test > 0 && waitpid(audio_test, &audio_status, 0) == audio_test &&
        WIFEXITED(audio_status) && !WEXITSTATUS(audio_status))
        print("userspace: audio qualification passed\n");
    else
        printf("userspace: audio qualification FAILED status=%d\n", audio_status);
#endif
    service::Supervisor compatibility(TU_ROLE_COMPATIBILITY);
    bool compatibility_running = !compatibility.start(5000);
    if (compatibility_running)
        print("init: signed compatibility service ready; views require compat-run\n");
    else
        printf("init: compatibility startup failed errno=%d\n", errno);
#if TUNIX_LX_WORKER_TEST
    linux_worker_tests(compatibility.scope());
#endif
#if TUNIX_LOG_DISK && TUNIX_ROOT_DISK
    // Exclusive numbered files retain previous boots, including the last log
    // after a forced reset. At most sixteen 4-MiB collectors' files are kept;
    // Linux or an administrator archives/removes them explicitly.
    if (filesystems_ready && disk_root_active &&
        (mkdir("/var/log", 0700) == 0 || errno == EEXIST)) {
        char log_path[64]{};
        bool available = false;
        for (unsigned slot = 0; slot < 16; ++slot) {
            snprintf(log_path, sizeof(log_path), "/var/log/kernel-%02u.log", slot);
            if (access(log_path, F_OK) && errno == ENOENT) {
                available = true;
                break;
            }
        }
        if (available) {
            const auto logger = fork();
            if (!logger) {
                // Do not keep unrelated provider/supervision handles alive.
                if (close_range(3, UINT32_MAX, 0))
                    _exit(1);
                char name[] = "dmesg", option[] = "--record";
                char* arguments[]{name, option, log_path, nullptr};
                execve("/recovery/bin/dmesg", arguments, nullptr);
                perror("init log collector");
                _exit(1);
            }
            if (logger > 0)
                printf("init: kernel log collector %s\n", log_path);
            else
                perror("init log collector fork");
        } else
            print("init: kernel log slots full; archive logs before next boot\n");
    }
#endif
#if TUNIX_ROOT_DISK
    if (filesystems_ready && disk_root_active)
        restore_capability_profiles();
#endif
    login::Manager logins;
    bool managed_login = false;
#if TUNIX_ROOT_DISK && (TUNIX_BUSYBOX || TUNIX_BASH)
    if (filesystems_ready && disk_root_active)
        managed_login = logins.start(nic_running ? primary_nic : -1,
                                     compatibility_running ? compatibility.scope() : -1);
#endif
    pid_t daemon_supervisor = -1;
#if TUNIX_ROOT_DISK
    daemon_supervisor = filesystems_ready && disk_root_active ? start_daemon_supervisor() : -1;
#endif
    pid_t interactive_child = -1;
    if (!managed_login) {
        interactive_child = fork();
        check(interactive_child >= 0, "interactive process fork");
        if (!interactive_child) {
            check(setsid() == getpid() && ioctl(0, TU_TIOCSCTTY, 0) == 0,
                  "interactive controlling terminal");
            // Give the interactive child only connection authority. Operating,
            // publication and supervision descriptors retain mandatory CLOEXEC.
            if (nic_running) {
                check(dup2(primary_nic, 3) == 3 && fcntl(3, F_SETFD, 0) == 0,
                      "NIC connection directory inheritance");
            }
            if (compatibility_running) {
                check(dup2(compatibility.scope(), 4) == 4 && !fcntl(4, F_SETFD, 0),
                      "compatibility connection directory inheritance");
            }
#if TUNIX_BUSYBOX
            char name[] = "/bin/sh", interactive[] = "-i";
            char path[] = "PATH=/usr/bin:/bin:/usr/sbin:/sbin:/recovery/bin", home[] = "HOME=/",
                 term[] = "TERM=tunix";
            char prompt[] = "PS1=tunix$ ", ethernet[] = "TUNIX_ETHERNET_FD=3";
            char compatibility_scope[] = "TUNIX_COMPAT_FD=4";
            char lang[] = "LANG=C.UTF-8";
            char* environment[10] = {path, home, term, prompt, lang};
            unsigned environment_count = 5;
            if (nic_running)
                environment[environment_count++] = ethernet;
            if (compatibility_running)
                environment[environment_count++] = compatibility_scope;
#if TUNIX_ROOT_DISK
            // The full disk environment uses zsh. /bin/sh remains BusyBox for
            // scripts, and the embedded recovery image has no ports dependency.
            char zsh[] = "/usr/bin/zsh", zsh_home[] = "HOME=/root",
                 zsh_shell[] = "SHELL=/usr/bin/zsh";
            char* zsh_arguments[] = {zsh, interactive, nullptr};
            environment[1] = zsh_home;
            environment[environment_count++] = zsh_shell;
            if (filesystems_ready)
                execve(zsh, zsh_arguments, environment);
            if (errno != ENOENT)
                print("init: disk zsh refused; using bootstrap shell\n");
            environment[1] = home;
            environment[--environment_count] = nullptr;
#endif
            char* arguments[] = {name, interactive, nullptr};
            execve(embedded_console ? "/recovery/bin/sh" : name, arguments, environment);
#if TUNIX_ROOT_DISK
            // Existing data images are never rewritten by a build. An older root
            // without sh can still reach the embedded recovery command suite.
            if (errno == ENOENT) {
                print("init: disk sh absent; using embedded recovery shell\n");
                execve("/recovery/bin/sh", arguments, environment);
            }
#endif
#elif TUNIX_BASH
            char name[] = "/bin/bash";
            char profile[] = "--noprofile", rc[] = "--norc", interactive[] = "-i";
            char path[] = "PATH=/usr/bin:/bin:/usr/sbin:/sbin", home[] = "HOME=/",
                 term[] = "TERM=dumb";
            char prompt[] = "PS1=tunix$ ";
            char ethernet[] = "TUNIX_ETHERNET_FD=3";
            char compatibility_scope[] = "TUNIX_COMPAT_FD=4";
            char lang[] = "LANG=C.UTF-8";
            char* environment[10] = {path, home, term, prompt, lang};
            unsigned environment_count = 5;
            if (nic_running)
                environment[environment_count++] = ethernet;
            if (compatibility_running)
                environment[environment_count++] = compatibility_scope;
            char* arguments[] = {name, profile, rc, interactive, nullptr};
            execve(embedded_console ? "/recovery/bin/bash" : name, arguments, environment);
#else
            char name[] = "/bin/keytest";
            char* arguments[] = {name, nullptr};
            execve(embedded_console ? "/recovery/bin/keytest" : name, arguments, nullptr);
#endif
            fail("interactive process exec");
        }
    }
    // Init remains the orphan reaper. PID 1 exiting is a fatal system error.
    for (;;) {
        if (tunix_power(TU_POWER_TAKE_BUTTON) == 1) {
            print("init: power button; requesting orderly reboot\n");
            if (tunix_power(TU_POWER_REBOOT) && errno != EBUSY)
                perror("init: power-button request");
        }
        if (tunix_power(TU_POWER_TAKE_REQUEST) > 0) {
            // The normal supervisor loop is suspended throughout shutdown.
            print("shutdown: stopping supervised user daemons\n");
            powerdown::daemons(daemon_supervisor);
            powerdown::users();
            print("shutdown: stopping Tunix services and drivers\n");
#if TUNIX_ROOT_DISK && TUNIX_WAYLAND_OUTPUT_TEST == 0
            powerdown::child(display_policy);
#endif
            logins.stop();
            audio.request_stop();
            powerdown::child(audio.pid(), false);
            sound.stop();
            usb_sound.request_stop();
            powerdown::child(usb_sound.pid(), false);
            devices.request_stop();
            powerdown::child(devices.pid(), false);
            compatibility.request_stop();
            powerdown::child(compatibility.pid(), false);
            if (network_running) {
                close(network.stop);
                powerdown::child(network.pid, false);
            }
            // The display policy restores the VT while input, terminal and
            // graphics providers are still present. Retire consumers first.
            powerdown::child(input_pid);
            powerdown::child(terminal_pid);
            nics.stop();
            graphics.stop();
            powerdown::finish();
        }
        int status;
        pid_t child;
        while ((child = waitpid(-1, &status, WNOHANG)) > 0) {
            logins.collected(child, status);
#if TUNIX_ROOT_DISK && TUNIX_WAYLAND_OUTPUT_TEST == 0
            if (child == display_policy) {
                display_policy = -1;
                recover_display = true;
            }
#endif
            if (child == daemon_supervisor) {
                daemon_supervisor = -1;
                print("init: ordinary daemon supervisor exited\n");
            }
            if (child == input_pid)
                input_pid = -1;
            if (child == terminal_pid) {
                terminal_pid = -1;
                print("init: terminal service exited; endpoints closed, no automatic restart\n");
            }
            sound.collected(child, status);
            usb_sound.collected(child, status);
            if (audio.collected(child, status))
                usb_sound.request_stop();
            if (devices.collected(child, status)) {
                print("init: device policy exited; reconciling a fresh snapshot\n");
                start_devices();
            }
            if (compatibility.collected(child, status)) {
                compatibility_running = false;
                print("init: compatibility service exited; views retired, no automatic restart\n");
            }
            if (network_running && child == network.pid) {
                network_running = false;
                close(network.scope);
                close(network.stop);
                network.scope = network.stop = -1;
                print(
                    "init: network service exited; existing contexts stay retired, no automatic restart\n");
            }
            const bool primary = graphics.primary_exited(child);
            if (graphics.collected(child, status)) {
#if TUNIX_ROOT_DISK && TUNIX_WAYLAND_OUTPUT_TEST == 0
                if (primary && display_policy > 0)
                    kill(display_policy, SIGKILL);
#endif
                if (primary && graphics.recover_primary_display())
                    print(graphics.guarded_display()
                              ? "init: replacement GPU reserved for protected login\n"
                              : "init: terminal attached to replacement GPU\n");
                else
                    print("init: GPU service exited\n");
            }
            if (nics.collected(child, status)) {
                print("init: NIC service exited; no automatic restart\n");
            }
#if TUNIX_BUSYBOX && TUNIX_ROOT_DISK
            if (child == interactive_child)
                print(WIFEXITED(status) && WEXITSTATUS(status) == 0
                          ? "init: interactive shell exited cleanly\n"
                          : "init: interactive shell exited abnormally\n");
#elif TUNIX_BUSYBOX
            if (child == interactive_child)
                print(WIFEXITED(status) && WEXITSTATUS(status) == 0
                          ? "init: BusyBox sh exited cleanly\n"
                          : "init: BusyBox sh exited abnormally\n");
#elif TUNIX_BASH
            if (child == interactive_child) {
                print(WIFEXITED(status) && WEXITSTATUS(status) == 0
                          ? "init: Bash exited cleanly\n"
                          : "init: Bash exited abnormally\n");
            }
#endif
        }
#if TUNIX_ROOT_DISK && TUNIX_WAYLAND_OUTPUT_TEST == 0
        if (recover_display) {
            timespec stamp{};
            if (!clock_gettime(CLOCK_MONOTONIC, &stamp)) {
                const uint64_t now = uint64_t(stamp.tv_sec) * 1000000000 + stamp.tv_nsec;
                if (now >= display_retry_at) {
                    display_retry_at = now + 1000000000;
                    const int current_scope = graphics.primary_scope();
                    // The kernel revokes the old output and input at owner exit.
                    // Wait for driver retirement and terminal repaint before routing keys.
                    if (current_scope >= 0 && graphics.guarded_display()) {
                        display_policy = graphics.start_display_policy();
                        if (display_policy > 0) {
                            recover_display = false;
                            print("init: display policy restarted with protected login\n");
                        }
                    } else if (current_scope >= 0 &&
                               (!tunix_rebind_display_terminal(current_scope) || errno == EBUSY) &&
                               !tunix_seat_control(TU_SEAT_TEXT, 0)) {
                        recover_display = false;
                        if (!access("/usr/bin/startwayland", X_OK)) {
                            display_policy = graphics.start_display_policy();
                            if (display_policy > 0)
                                print("init: display policy restarted; text VT restored\n");
                            else
                                perror("init: restart display-srv");
                        }
                    }
                }
            }
        }
#endif
        if (retry_audio.due(audio))
            start_audio();
        if (audio.pid() > 0) {
            discover_sound();
            sound.recover_sound();
            if (TUNIX_USB_BOOT && retry_usb_sound.due(usb_sound))
                start_usb_sound();
        }
        logins.tick();
        delay(100000000);
    }
}

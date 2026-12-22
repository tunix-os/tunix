// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/terminal_direct.h>
#include <tunix/capability.h>
#include <termios.h>
#include <pthread.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool okay, const char* message) {
    if (okay)
        return;
    constexpr char prefix[] = "terminal-direct: FAILED ";
    tunix_syscall6(TU_WRITE, 2, uintptr_t(prefix), sizeof(prefix) - 1, 0, 0, 0);
    tunix_syscall6(TU_WRITE, 2, uintptr_t(message), strlen(message), 0, 0, 0);
    tunix_syscall6(TU_WRITE, 2, uintptr_t("\n"), 1, 0, 0, 0);
    _exit(98);
}

void collect(pid_t child) {
    int status;
    check(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
              !WEXITSTATUS(status),
          "child completion");
}

tunix_terminal_direct_stats stats() {
    tunix_terminal_direct_stats result{};
    tunix_terminal_direct_statistics(&result);
    return result;
}

tunix_terminal_control_page* enroll(int fd) {
    tunix_terminal_message request{};
    request.argument = fd;
    check(!tunix_terminal_service(TU_TERMINAL_ENROLL, &request), "explicit enrollment");
    auto* control = reinterpret_cast<tunix_terminal_control_page*>(request.token);
    check(control && control->identity == request.id && control->open == 1 &&
              control->descriptor == unsigned(fd),
          "kernel control identity");
    tunix_service_binding generic{
        1, sizeof(tunix_service_binding), TU_INTERFACE_TERMINAL, 0, fd, 0, 0, 0, 0, 0};
    check(!tunix_service_binding_control(TU_BINDING_ENROLL, &generic) &&
              generic.identity == request.id && generic.control == request.token,
          "generic and legacy enrollment share binding identity");
    generic.control = generic.identity = 0;
    generic.interface = UINT32_MAX;
    check(tunix_service_binding_control(TU_BINDING_ENROLL, &generic) == -1 && errno == ENOTSUP,
          "unknown interface grants no authority");
    generic.interface = TU_INTERFACE_TERMINAL;
    generic.reserved = 1;
    check(tunix_service_binding_control(TU_BINDING_ENROLL, &generic) == -1 && errno == EINVAL,
          "generic enrollment reserved fields");
    return control;
}

struct SharedChild {
    tunix_terminal_control_page* old;
    unsigned denied = 0;
};

int shared_child(void* pointer) {
    auto& state = *static_cast<SharedChild*>(pointer);
    tunix_terminal_message request{};
    request.argument = 1;
    const bool denied = !state.old->open &&
                        tunix_terminal_service(TU_TERMINAL_ENROLL, &request) == -1 &&
                        errno == ENOTSUP;
    __atomic_store_n(&state.denied, unsigned(denied), __ATOMIC_RELEASE);
    return denied ? 0 : 1;
}

struct DescriptorRace {
    unsigned ready = 0, start = 0;
    uint64_t direct = 0;
};

void* racing_writer(void* pointer) {
    auto& state = *static_cast<DescriptorRace*>(pointer);
    check(write(10, ".", 1) == 1, "thread direct enrollment");
    state.direct = stats().completed;
    __atomic_store_n(&state.ready, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&state.start, __ATOMIC_ACQUIRE))
        sched_yield();
    for (unsigned i = 0; i < 64; ++i) {
        const auto result = write(10, ".", 1);
        check(result == 1 || (result == -1 && (errno == EBADF || errno == EIO)),
              "concurrent descriptor replacement result");
        sched_yield();
    }
    return nullptr;
}

void descriptor_race() {
    check(setsid() == getpid() && !ioctl(0, TU_TIOCSCTTY, 0), "race controlling session");
    check(dup2(1, 10) == 10, "race descriptor");
    DescriptorRace state;
    pthread_t thread;
    check(!pthread_create(&thread, nullptr, racing_writer, &state), "race writer thread");
    while (!__atomic_load_n(&state.ready, __ATOMIC_ACQUIRE))
        sched_yield();
    auto* original = enroll(10);
    check(state.direct, "same-process thread uses direct transport");
    __atomic_store_n(&state.start, 1u, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 16; ++i) {
        check(!close(10) && dup2(1, 10) == 10, "concurrent close and replacement");
        sched_yield();
    }
    check(!pthread_join(thread, nullptr) && !original->open && !close(10),
          "retired thread cache remains safe");
}

void run() {
    check(setsid() == getpid() && !ioctl(0, TU_TIOCSCTTY, 0), "controlling session");
    const auto before = stats();
    check(write(1, "direct-test: ", 13) == 13, "initial write");
    auto* control = enroll(1);
    check(stats().completed > before.completed, "libc used shared transport");
    for (unsigned i = 0; i < 32; ++i)
        check(write(1, ".", 1) == 1, "active shared writes");
    const auto committed = stats().requests;
    check(write(1, reinterpret_cast<void*>(1), 4) == -1 && errno == EFAULT &&
              stats().requests == committed && stats().copy_faults,
          "failed copy stays unpublished");
    char* memory = static_cast<char*>(
        mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(memory != MAP_FAILED && !mprotect(memory + 4096, 4096, PROT_NONE), "copy guard");
    memory[4093] = 'B';
    memory[4094] = 'A';
    memory[4095] = 'D';
    check(write(1, memory + 4093, 6) == -1 && errno == EFAULT && stats().requests == committed,
          "partial failed copy stays unpublished");
    check(!munmap(memory, 8192), "copy guard release");
    check(mprotect(control, 4096, PROT_READ | PROT_WRITE) == -1 && munmap(control, 4096) == -1,
          "control mapping protected");
    tunix_service_binding invalid{
        1, sizeof(tunix_service_binding), TU_INTERFACE_TERMINAL, 0, -1, 0, control->identity, 0, 0,
        0};
    check(tunix_service_binding_control(TU_BINDING_WAIT, &invalid) == -1 && errno == EINVAL,
          "generic wait rejects zero sequence");
    invalid.descriptor = 0;
    check(tunix_service_binding_control(TU_BINDING_KICK, &invalid) == -1 && errno == EINVAL,
          "generic kick requires identity-only request");
    invalid = {1, sizeof(tunix_service_binding), TU_INTERFACE_TERMINAL, 0, 255, 0, 0, 0, 0, 0};
    check(tunix_service_binding_control(TU_BINDING_ENROLL, &invalid) == -1 && errno == EBADF,
          "generic enrollment checks real descriptor");
    // Enrollment prepares both sides before publishing the client's address.
    // A refused result copy must detach the worker and reclaim all live aliases.
    auto* refused = static_cast<tunix_terminal_message*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(refused != MAP_FAILED && dup2(1, 20) == 20, "failed enrollment fixture");
    refused->argument = 20;
    check(!mprotect(refused, 4096, PROT_READ) &&
              tunix_terminal_service(TU_TERMINAL_ENROLL, refused) == -1 && errno == EFAULT,
          "failed enrollment result copy");
    check(enroll(20)->open && write(20, ".", 1) == 1 && !close(20) && !munmap(refused, 4096),
          "fresh enrollment after failed publication");
    auto* generic_refused = static_cast<tunix_service_binding*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(generic_refused != MAP_FAILED && dup2(1, 20) == 20, "generic failed publication fixture");
    *generic_refused = {1, sizeof(tunix_service_binding), TU_INTERFACE_TERMINAL, 0, 20, 0, 0, 0, 0,
                        0};
    check(!mprotect(generic_refused, 4096, PROT_READ) &&
              tunix_service_binding_control(TU_BINDING_ENROLL, generic_refused) == -1 &&
              errno == EFAULT,
          "generic failed copyout rolls back attachment");
    check(enroll(20)->open && !close(20) && !munmap(generic_refused, 4096),
          "generic fresh enrollment after rollback");
    const auto direct_before_raw = stats().completed;
    check(tunix_syscall6(TU_WRITE, 1, uintptr_t(" raw "), 5, 0, 0, 0) == 5 &&
              stats().completed == direct_before_raw,
          "raw write remains mediated");

    auto* request = reinterpret_cast<tunix_terminal_request_page*>(control->request_address);
    __atomic_store_n(&request->busy, 1u, __ATOMIC_RELEASE);
    const auto parent_identity = control->identity;
    const auto child = tunix_syscall6(TU_FORK, 0, 0, 0, 0, 0, 0);
    if (!child) {
        check(!control->open, "raw fork inherited closed control");
        tunix_terminal_message foreign{};
        foreign.token = parent_identity;
        check(tunix_terminal_service(TU_TERMINAL_KICK, &foreign) == -1 && errno == EIO,
              "inherited identity grants no authority");
        tunix_service_binding foreign_generic{1,
                                              sizeof(tunix_service_binding),
                                              TU_INTERFACE_TERMINAL,
                                              0,
                                              -1,
                                              0,
                                              parent_identity,
                                              0,
                                              0,
                                              0};
        check(tunix_service_binding_control(TU_BINDING_KICK, &foreign_generic) == -1 &&
                  errno == EIO,
              "generic foreign identity grants no authority");
        const auto old = stats().completed;
        check(write(1, "fork ", 5) == 5 && stats().completed > old, "raw fork fresh enrollment");
        _exit(0);
    }
    collect(pid_t(child));
    check(control->open && request->busy == 1, "child cannot mutate parent credit");
    __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);

    const auto saved = dup(1);
    check(saved >= 0, "saved descriptor");
    check(!tunix_fd_rights_limit(1, TU_RIGHT_ALL & ~uint64_t(TU_RIGHT_WRITE)) && !control->open,
          "rights withdrawal closes mapping");
    check(write(1, "x", 1) == -1 && errno == EPERM, "attenuated write refused");
    check(dup2(saved, 1) == 1 && write(1, "rights ", 7) == 7, "fresh descriptor authority");
    control = enroll(1);
    const auto null = open("/dev/null", O_WRONLY);
    check(null >= 0 && dup2(null, 1) == 1 && !control->open, "dup2 closes old mapping");
    const auto previous = stats().completed;
    check(write(1, "not-a-terminal", 14) == 14 && stats().completed == previous,
          "replacement descriptor bypasses stale cache");
    check(dup2(saved, 1) == 1 && !close(null), "restore console");
    control = enroll(1);
    check(!tcsetpgrp(0, getpgrp()) && !control->open, "foreground transition closes cohort");
    check(write(1, "foreground ", 11) == 11, "foreground fresh enrollment");

    control = enroll(1);
    auto* stack = static_cast<char*>(
        mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(stack != MAP_FAILED, "shared VM stack");
    SharedChild shared{control};
    const auto vm_child = clone(shared_child, stack + 65536, TU_CLONE_VM | SIGCHLD, &shared,
                                nullptr, nullptr, nullptr);
    collect(vm_child);
    check(!control->open && __atomic_load_n(&shared.denied, __ATOMIC_ACQUIRE),
          "cross-process VM sharing withdraws direct access");
    check(!munmap(stack, 65536), "shared VM stack release");
    control = enroll(1); // Exclusive ownership has returned.
    check(control->open, "exclusive VM can enroll again");
    // Independent address spaces sharing descriptors must also withdraw before
    // publishing the second owner. The old control pointer remains readable.
    stack = static_cast<char*>(
        mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(stack != MAP_FAILED, "shared files stack");
    SharedChild files{control};
    collect(clone(shared_child, stack + 65536, TU_CLONE_FILES | SIGCHLD, &files, nullptr, nullptr,
                  nullptr));
    check(!control->open && !munmap(stack, 65536), "shared files close old mapping");
    control = enroll(1);
    check(!fcntl(saved, F_SETFL, O_NONBLOCK) && !control->open,
          "shared description flag change closes cohort");
    check(!fcntl(saved, F_SETFL, 0), "restore flags");
    check(!close(saved), "close saved descriptor");
    control = enroll(1);
    request = reinterpret_cast<tunix_terminal_request_page*>(control->request_address);
    auto* response =
        reinterpret_cast<const tunix_terminal_response_page*>(control->response_address);
    __atomic_store_n(&request->busy, 1u, __ATOMIC_RELEASE);
    request->operation = TU_TERMINAL_WRITE;
    request->size = TU_TERMINAL_TRANSFER + 1;
    const auto invalid_sequence = __atomic_add_fetch(&request->sequence, 1u, __ATOMIC_RELEASE);
    tunix_terminal_message wait{};
    wait.token = control->identity;
    wait.argument = invalid_sequence;
    check(!tunix_terminal_service(TU_TERMINAL_WAIT, &wait) && response->result == -EINVAL,
          "untrusted shared length rejected");
    check(tunix_terminal_service(TU_TERMINAL_WAKE, &wait) == -1 && errno == EPERM,
          "ordinary client cannot impersonate service wake");
    __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE);
    const auto protected_child = fork();
    if (!protected_child) {
        // Test a fresh live mapping, not only the inert fork pages.
        *reinterpret_cast<volatile uint32_t*>(enroll(1)) = 1;
        _exit(99);
    }
    int status;
    check(protected_child > 0 && waitpid(protected_child, &status, 0) == protected_child &&
              WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV,
          "control is hardware read-only");
    const auto response_child = fork();
    if (!response_child) {
        auto* own = enroll(1);
        *reinterpret_cast<volatile uint32_t*>(own->response_address) = 1;
        _exit(99);
    }
    check(response_child > 0 && waitpid(response_child, &status, 0) == response_child &&
              WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV,
          "service response is hardware read-only to client");
    bool exhausted = false;
    for (unsigned i = 0; i < 64; ++i) {
        check(!tcsetpgrp(0, getpgrp()), "bounded foreground transition");
        tunix_terminal_message attempt{};
        attempt.argument = 1;
        if (tunix_terminal_service(TU_TERMINAL_ENROLL, &attempt)) {
            check(errno == ENOMEM || errno == EAGAIN, "bounded refusal reason");
            exhausted = true;
            break;
        }
    }
    const auto before_growth = stats().requests;
    constexpr char grown[] = "retained mapping growth passed\n";
    check(!exhausted && write(1, grown, sizeof(grown) - 1) == sizeof(grown) - 1 &&
              stats().requests > before_growth,
          "retained addresses scale past the former quota");
}
}

extern "C" void terminal_direct_tests() {
    const auto child = fork();
    if (!child) {
        run();
        _exit(0);
    }
    collect(child);
    const auto race = fork();
    if (!race) {
        descriptor_race();
        _exit(0);
    }
    collect(race);
    constexpr char marker[] =
        "userspace: direct terminal writes/fork/rights/foreground/CLONE_VM passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif

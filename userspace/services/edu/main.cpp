// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../build_version.hpp"
#include "device.hpp"
#include "../reference/runtime.hpp"
#include <tunix/capability.h>
#include <tunix/internal/account_ids.hpp>
#include <tunix/ipc.h>
#include <sys/socket.h>
#include <stdlib.h>
#include <string.h>
#include <tunix/service.h>
#include <pthread.h>

namespace {
constexpr auto edu_id = tunix::accounts::core::edu;

int bootstrap(char** env) {
    using edu::check;
    if (tunix_service_role() != TU_ROLE_EDU) {
        return 77; // An ordinary invocation of this signed file has no role.
    }
    check(env && !*env && getuid() == edu_id && geteuid() == edu_id && getgid() == edu_id &&
              getegid() == edu_id && getgroups(0, nullptr) == 0,
          "controlled credentials and environment");
    uint64_t rights;
    check(!tunix_device_rights_get(&rights) && !rights, "no inherited device rights");
    check(fcntl(0, F_GETFD) == -1 && errno == EBADF, "no inherited stdin");
    for (int fd = 1; fd <= 2; ++fd) {
        check(!tunix_fd_rights_get(fd, &rights) && rights == (TU_RIGHT_WRITE | TU_RIGHT_STAT),
              "fresh attenuated diagnostics");
    }
    for (int fd = 3; fd < TU_OPEN_MAX; ++fd) {
        check(fcntl(fd, F_GETFD) == -1 && errno == EBADF, "no inherited descriptors");
    }
    struct sigaction action{};
    check(!sigaction(SIGUSR1, nullptr, &action) && action.sa_handler == SIG_DFL,
          "fresh signal dispositions");
#if TUNIX_SELF_TESTS
    pthread_t worker;
    check(
        !pthread_create(
            &worker, nullptr,
            [](void*) -> void* { return reinterpret_cast<void*>(uintptr_t(tunix_service_role())); },
            nullptr),
        "role worker creation");
    void* worker_role;
    check(!pthread_join(worker, &worker_role) && uintptr_t(worker_role) == TU_ROLE_EDU,
          "threads share process role");
    char missing[] = "/missing", name[] = "/usr/libexec/drivers/edu-drv";
    char after[] = "--service-after-exec";
    char* args[]{name, after, nullptr};
    char* empty[]{nullptr};
    check(execve(missing, args, empty) == -1 && errno == ENOENT &&
              tunix_service_role() == TU_ROLE_EDU,
          "failed exec retains role");
    check(fork() == -1 && errno == EPERM, "hardware role cannot fork provider state");
    check(!raise(SIGSTOP), "service lifecycle checkpoint");
    execve(name, args, empty);
    check(false, "controlled service exec");
#else
    printf("service-launch: EDU bootstrap ready; no hardware requested\n");
    for (;;) {
        pause();
    }
#endif
    return 1;
}

int controlled_device(char** env, uint64_t instance) {
    using edu::check;
    check(tunix_service_role() == TU_ROLE_EDU && env && !*env && geteuid() == edu_id && instance,
          "controlled hardware launch identity");
    edu::Device device;
    device.operating = 0;
    check(fcntl(0, F_GETFD) == FD_CLOEXEC && fcntl(0, F_SETFD, 0) == -1 && errno == EPERM,
          "role operating descriptor is image-bound");
    auto r = edu::request(TUNIX_DEVICE_PREPARE);
    check(edu::call(0, r) && r.bytes == 8192 && r.argument == 0x1000, "role grant preparation");
    device.mmio = reinterpret_cast<volatile uint32_t*>(r.mapping[0]);
    device.arena = reinterpret_cast<volatile uint8_t*>(r.mapping[1]);
    device.irq = r.descriptors[0];
    device.activate();
    check(fork() == -1 && errno == EBUSY, "role grant prevents fork");
    check(tunix_service_listen(3, "unapproved", SOCK_SEQPACKET | SOCK_NONBLOCK, 4) == -1 &&
              errno == EPERM,
          "kernel publication scope fixes the endpoint name");
    const int listener = tunix_service_listen(3, "edu", SOCK_SEQPACKET | SOCK_NONBLOCK, 4);
    check(listener >= 0 && fcntl(listener, F_SETFD, 0) == -1 && errno == EPERM,
          "controlled listener is image-bound");
    close(3);
    check(!tunix_cap_enter(), "controlled device confinement");
    service_reference::Config config{};
    config.instance = instance;
    config.workers = 1;
    config.allowed_uid = 0; // Initial compiled client policy: init and its UID-0 applications.
    config.transform = edu::Device::transform;
    config.transform_context = &device;
    const char ready = 1;
    check(write(5, &ready, 1) == 1, "controlled driver readiness");
    close(5);
    service_reference::Statistics statistics{};
    check(!service_reference::run_service(listener, 4, config, statistics) &&
              !statistics.remaining.requests && !statistics.remaining.bytes &&
              !statistics.remaining.responses,
          "controlled driver shutdown");
    printf("service-device: controlled EDU DMA/IRQ service completed=%llu\n",
           static_cast<unsigned long long>(statistics.completed));
    return 0;
}
}

extern "C" int main(int argc, char** argv, char** env) {
    if (tunix::service::report_version(argc, argv, "edu-drv"))
        return 0;
    using edu::check;
    if (argc == 2 && !strcmp(argv[1], "--service-bootstrap")) {
        return bootstrap(env);
    }
    if (argc == 3 && !strcmp(argv[1], "--service-device")) {
        return controlled_device(env, strtoull(argv[2], nullptr, 10));
    }
#if TUNIX_SELF_TESTS
    if (argc == 2 && !strcmp(argv[1], "--service-after-exec")) {
        check(tunix_service_role() == TU_ROLE_NONE, "successful exec drops role");
        check(tunix_service_start(TU_ROLE_EDU) == -1 && errno == EPERM,
              "exec image cannot reacquire role");
        return 42;
    }
#endif
    if (argc == 3 && !strcmp(argv[1], "--retired-exec")) {
        check(fcntl(atoi(argv[2]), F_GETFD) == -1 && errno == EBADF,
              "exec closes operating handle");
        const auto child = fork();
        check(child >= 0, "exec detached CPU authority");
        if (!child) {
            _exit(0);
        }
        int status;
        check(waitpid(child, &status, 0) == child && status == 0, "post-exec fork completion");
        printf("device-user: successful exec detached device authority\n");
        return 0;
    }
    check(argc == 5, "driver arguments");
    const int ticket = atoi(argv[1]), scope = atoi(argv[2]), stop = atoi(argv[3]),
              ready = atoi(argv[4]);
    // The launcher passes exactly these handles; discard every unrelated inherited
    // descriptor before claiming physical authority (including the manager handle).
    unsigned first = 3;
    const int retained[]{ticket, scope, stop, ready};
    for (;;) {
        unsigned next = UINT32_MAX;
        for (int fd : retained)
            if (fd >= 3 && unsigned(fd) >= first && unsigned(fd) < next)
                next = unsigned(fd);
        if (first < next)
            check(!close_range(first, next - 1, 0), "close inherited descriptors");
        if (next == UINT32_MAX)
            break;
        first = next + 1;
    }
    edu::Device device;
    device.claim(ticket);
    const int listener =
        tunix_service_listen(scope, "edu", SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 4);
    close(scope);
    close(0);
    for (int fd = 1; fd <= 2; ++fd) {
        check(!tunix_fd_rights_limit(fd, TU_RIGHT_WRITE | TU_RIGHT_STAT), "diagnostic attenuation");
    }
    check(listener >= 0 && !tunix_device_rights_limit(0) && !tunix_cap_enter(),
          "driver confinement");
    service_reference::Config config{};
    config.workers = 1; // EDU has one hardware command slot; driver-local serialization.
    config.allowed_uid = geteuid();
    config.transform = edu::Device::transform;
    config.transform_context = &device;
    const char byte = 1;
    check(write(ready, &byte, 1) == 1, "driver ready");
    close(ready);
    service_reference::Statistics stats{};
    check(!service_reference::run_service(listener, stop, config, stats), "driver shutdown");
    check(stats.completed == 2 && !stats.remaining.requests && !stats.remaining.bytes &&
              !stats.remaining.responses,
          "service request credits");
    printf("device-user: confined EDU service DMA/IRQ copied/shared requests passed\n");
    // Deliberately rely on owner-loss retirement; arena and MMIO are still active.
    return 0;
}

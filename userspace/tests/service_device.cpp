// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../services/edu/device.hpp"
#include "../services/reference/client.hpp"
#include "../services/supervisor.hpp"
#include <tunix/service.h>
#include <tunix/capability.h>
#include <tunix/device_manager.h>
#include <tunix/ipc.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#if TUNIX_IOMMU_USER_LAB
namespace {
using edu::check;

void empty() {
    const auto deadline = service_reference::monotonic_ns() + 5000000000;
    do {
        auto status = edu::request(TUNIX_DEVICE_STATUS);
        check(edu::call(3, status), "role cleanup accounting");
        if (!status.argument && !status.bytes) {
            return;
        }
        const timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    } while (service_reference::monotonic_ns() < deadline);
    check(false, "role grant reclamation deadline");
}

void completed(pid_t pid) {
    int status;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status),
          "controlled driver completion");
}

void ready(const tunix_service_launch& launch) {
    pollfd event{launch.ready, POLLIN, 0};
    char byte = 0;
    check(poll(&event, 1, 5000) == 1 && read(launch.ready, &byte, 1) == 1 && byte == 1,
          "kernel launched service readiness");
    close(launch.ready);
}

tunix_service_launch start(int scope = -1) {
    tunix_service_launch launch{};
    const auto deadline = service_reference::monotonic_ns() + 5000000000;
    while (scope < 0 ? tunix_service_start_device(TU_ROLE_EDU, &launch)
                     : tunix_service_restart_device(TU_ROLE_EDU, scope, &launch)) {
        check(errno == EAGAIN && service_reference::monotonic_ns() < deadline,
              "kernel role device start");
        const timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    }
    check(launch.pid > 0 && launch.uid == 1 && !launch.reserved && launch.instance,
          "kernel role launch output");
    ready(launch);
    return launch;
}

void stop(const tunix_service_launch& launch) {
    close(launch.stop);
    completed(launch.pid);
    close(launch.scope);
}

void request_at(int scope, const tunix_service_endpoint& endpoint, bool shared) {
    service_reference::ServiceClient client;
    check(!(shared ? client.connect_shared(scope, "edu", endpoint.instance, endpoint.pid, 65536,
                                           2000, endpoint.uid)
                   : client.connect(scope, "edu", endpoint.instance, endpoint.pid, 2000,
                                    endpoint.uid)),
          "supervised instance setup");
    uint8_t input[]{0x12, 0x34, 0x56, 0x78};
    service_reference::RequestToken token;
    service_reference::RequestResult result;
    check(!client.submit(service_reference::Operation::transform, input, sizeof(input),
                         sizeof(input), token) &&
              !client.wait(token, result, service_reference::monotonic_ns() + 5000000000) &&
              result.outcome == service_reference::Outcome::done && result.size == sizeof(input),
          "supervised DMA request");
    for (unsigned i = 0; i < sizeof(input); ++i) {
        check(result.data[i] == (input[i] ^ 0x5a), "supervised DMA result");
    }
    check(!client.release(token), "supervised request release");
}

void supervision() {
    service::Supervisor supervisor(TU_ROLE_EDU);
    check(!supervisor.start(), "supervisor startup and readiness");
    const int scope = supervisor.scope();
    tunix_service_endpoint initial{};
    check(!tunix_service_query(scope, &initial) && initial.pid == supervisor.pid(),
          "kernel instance discovery");
    tunix_service_launch unused{};
    check(tunix_service_restart_device(TU_ROLE_EDU, scope, &unused) == -1 && errno == EBUSY,
          "cannot retarget a live provider");
    int go[2], report[2];
    check(!pipe(go) && !pipe(report), "client supervision pipes");
    const auto client = fork();
    check(client >= 0, "ordinary inherited-scope client");
    if (!client) {
        for (int fd = 3; fd < TU_OPEN_MAX; ++fd) {
            if (fd != scope && fd != go[0] && fd != report[1]) {
                close(fd);
            }
        }
        check(tunix_service_role() == TU_ROLE_NONE &&
                  tunix_service_restart_device(TU_ROLE_EDU, scope, &unused) == -1 && errno == EPERM,
              "connection authority cannot retarget or launch");
        check(!tunix_cap_enter(), "client confines after connection handoff");
        request_at(scope, initial, false);
        char byte = 1;
        check(write(report[1], &byte, 1) == 1 && read(go[0], &byte, 1) == 1,
              "client waits for supervisor replacement");
        tunix_service_endpoint next{};
        check(!tunix_service_query(scope, &next) && next.instance != initial.instance,
              "inherited handle resolves a new instance");
        service_reference::ServiceClient stale;
        check(stale.connect(scope, "edu", initial.instance, initial.pid, 2000, initial.uid) == -1,
              "old expected identity cannot authenticate replacement");
        request_at(scope, next, true);
        _exit(0);
    }
    close(go[0]);
    close(report[1]);
    char byte;
    check(read(report[0], &byte, 1) == 1, "first client request completed");
    close(report[0]);
    check(!supervisor.stop() && WIFEXITED(supervisor.status()) && !WEXITSTATUS(supervisor.status()),
          "supervised graceful shutdown and reap");
    check(tunix_service_query(scope, &initial) == -1 && errno == ECONNREFUSED,
          "directory reports provider loss");
    empty(); // A reaped owner can still retain the shared isolation group briefly.
    auto* output = static_cast<tunix_service_launch*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(output != MAP_FAILED && !mprotect(output, 4096, PROT_READ), "restart output fault page");
    check(tunix_service_restart_device(TU_ROLE_EDU, scope, output) == -1 && errno == EFAULT,
          "failed restart preserves rendezvous");
    munmap(output, 4096);
    empty();
    check(tunix_service_query(scope, &initial) == -1 && errno == ECONNREFUSED,
          "failed replacement is never visible");
    check(!supervisor.start() && supervisor.scope() == scope,
          "explicit restart keeps client handle");
    check(write(go[1], &byte, 1) == 1, "announce replacement readiness");
    close(go[1]);
    completed(client);
    int stopped;
    check(!kill(supervisor.pid(), SIGSTOP) &&
              waitpid(supervisor.pid(), &stopped, WUNTRACED) == supervisor.pid() &&
              WIFSTOPPED(stopped),
          "provider stopped before grace deadline");
    check(!supervisor.stop(10) && WIFSIGNALED(supervisor.status()) &&
              WTERMSIG(supervisor.status()) == SIGKILL,
          "bounded shutdown escalates a stopped provider");
    empty();
    printf(
        "service-device: inherited connection handoff, identity refresh and bounded supervision passed\n");
}

#if TUNIX_IOMMU_RETIRE_TEST
// The fixture has no unrelated hardware launches. Observe the grant owner
// directly instead of inferring retirement from a process exit or a delay.
uint64_t binding(int fd, unsigned action) {
    pollfd event{fd, POLLIN, 0};
    tunix_device_event next{};
    check(poll(&event, 1, 10000) == 1 && read(fd, &next, sizeof(next)) == sizeof(next) &&
              next.action == action && next.device.id,
          "PCI grant lifecycle");
    const auto& r = next.device;
    check(action == TU_DEV_UNBIND ? !(r.flags & TU_DEV_F_BOUND) && !r.driver[0]
                                  : (r.flags & TU_DEV_F_BOUND) && !strcmp(r.driver, "edu-drv"),
          "binding follows grant lifetime");
    check(bool(r.flags & TU_DEV_F_FAULT) == (action == TU_DEV_FAULT),
          "only quarantined hardware reports a fault");
    return r.id;
}

bool quarantine() {
    printf("service-device: QEMU role retirement profile ready\n");
    fflush(stdout);
    char line[8]{};
    check(read(0, line, sizeof(line)) >= 1 && (line[0] == 'n' || line[0] == 'q'),
          "role retirement profile");
    if (line[0] == 'n') {
        return false;
    }
    const int events = tunix_device_watch(TU_DEV_MASK(TU_DEV_PCI), O_NONBLOCK);
    check(events >= 0, "monitor role grant retirement");
    const auto first = start();
    const auto original = binding(events, TU_DEV_BIND);
    printf("service-device: QEMU role readback injection ready\n");
    fflush(stdout);
    check(read(0, line, sizeof(line)) >= 1 && line[0] == 'q', "role readback injection");
    check(!kill(first.pid, SIGKILL), "terminate role with uncertain hardware");
    int status;
    check(waitpid(first.pid, &status, 0) == first.pid && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL,
          "quarantined role collected");
    close(first.stop);
    check(binding(events, TU_DEV_FAULT) == original, "quarantine retains original binding");
    // A supervised directory is bound to one controller. Its restart must
    // fail, even though a fresh request can use the independent peer.
    tunix_service_launch refused{};
    check(tunix_service_restart_device(TU_ROLE_EDU, first.scope, &refused) == -1 && errno == EAGAIN,
          "quarantine cannot retarget the original directory");
    int directory = -1;
    uint64_t independent = 0;
    for (unsigned round = 0; round < 2; ++round) {
        const auto peer = start(directory);
        const auto id = binding(events, TU_DEV_BIND);
        if (directory < 0) {
            directory = peer.scope;
            independent = id;
        }
        check(id != original && id == independent, "peer scope retains its own identity");
        tunix_service_launch excess{};
        check(tunix_service_start_device(TU_ROLE_EDU, &excess) == -1 && errno == EAGAIN,
              "quarantined role keeps its instance and budget charged");
        check(tunix_service_start(TU_ROLE_EDU) == -1 && errno == EAGAIN,
              "quarantine forbids even a grant-free third role");
        close(peer.stop);
        completed(peer.pid); // Keep the inherited rendezvous across replacements.
        check(binding(events, TU_DEV_UNBIND) == independent, "only the peer retires");
        const auto deadline = service_reference::monotonic_ns() + 5000000000;
        do {
            auto r = edu::request(TUNIX_DEVICE_STATUS);
            check(edu::call(3, r), "retained role accounting");
            if (r.argument == 1 && r.bytes == 8192) {
                break;
            }
            check(service_reference::monotonic_ns() < deadline, "peer grant cleanup");
            const timespec tick{0, 1000000};
            nanosleep(&tick, nullptr);
        } while (true);
    }
    printf(
        "service-device: collected quarantine retains role and 8192 bytes; peer restart passed\n");
    close(events);
    close(directory);
    close(first.scope);
    close(3);
    return true;
}
#endif
}

extern "C" bool service_device_tests() {
    check(tunix_service_role() == TU_ROLE_INIT, "kernel granter caller");
    tunix_service_launch launch{};
    const auto child = fork();
    check(child >= 0, "unendorsed launch attempt");
    if (!child) {
        check(tunix_service_start_device(TU_ROLE_EDU, &launch) == -1 && errno == EPERM,
              "unsigned caller cannot request hardware");
        _exit(0);
    }
    completed(child);
    auto* output = static_cast<tunix_service_launch*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(output != MAP_FAILED && !mprotect(output, 4096, PROT_READ), "launch output page");
    const auto failed = tunix_service_start_device(TU_ROLE_EDU, output);
    if (failed == -1 && (errno == ENOTSUP || errno == EBUSY)) {
        // Explicit merged/ACS-negative fixtures must also deny the kernel role path.
        empty();
        munmap(output, 4096);
        printf("service-device: platform group admission refused\n");
        return false;
    }
    check(failed == -1 && errno == EFAULT, "checked output rolls back role grant");
    munmap(output, 4096);
    empty();
    int status;
    // Init also owns the persistent terminal service now. There must be no
    // waitable launch child; ECHILD would incorrectly require killing that peer.
    check(waitpid(-1, &status, WNOHANG) == 0,
          "failed start leaves no waitable child beside the terminal service");
    for (unsigned round = 0; round < 2; ++round) {
        launch = start();
        check(tunix_service_listen(launch.scope, "edu", SOCK_SEQPACKET, 1) == -1 && errno == EPERM,
              "client scope cannot impersonate the provider");
        for (unsigned shared = 0; shared < 2; ++shared) {
            service_reference::ServiceClient client;
            const int error = shared ? client.connect_shared(launch.scope, "edu", launch.instance,
                                                             launch.pid, 65536, 2000, launch.uid)
                                     : client.connect(launch.scope, "edu", launch.instance,
                                                      launch.pid, 2000, launch.uid);
            check(!error, "kernel-created publication scope authentication");
            uint8_t input[256];
            for (unsigned i = 0; i < sizeof(input); ++i)
                input[i] = uint8_t(i ^ (round + shared));
            service_reference::RequestToken token;
            service_reference::RequestResult result;
            check(!client.submit(service_reference::Operation::transform, input, sizeof(input),
                                 sizeof(input), token) &&
                      !client.wait(token, result, service_reference::monotonic_ns() + 5000000000) &&
                      result.outcome == service_reference::Outcome::done &&
                      result.size == sizeof(input),
                  "role-authorized DMA service reply");
            for (unsigned i = 0; i < sizeof(input); ++i)
                check(result.data[i] == (input[i] ^ 0x5a), "role-authorized DMA result");
            check(!client.release(token), "role request release");
        }
        close(launch.stop);
        completed(launch.pid);
        check(tunix_service_connect(launch.scope, "edu", SOCK_NONBLOCK) == -1 &&
                  errno == ECONNREFUSED,
              "retired provider cannot be impersonated");
        close(launch.scope);
        empty();
    }
    printf(
        "service-device: role budgets, protected startup, copied/shared DMA and restart passed\n");
    supervision();
    const auto first = start();
    tunix_service_launch second{};
    if (tunix_service_start_device(TU_ROLE_EDU, &second)) {
        check(errno == EBUSY, "second role obeys shared isolation group");
        stop(first);
        empty();
        printf("service-device: sibling group excludes concurrent role grant\n");
        return false;
    }
    ready(second);
    check(first.instance != second.instance && first.pid != second.pid,
          "independent role identities");
    check(tunix_service_start_device(TU_ROLE_EDU, &launch) == -1 && errno == EAGAIN,
          "live role-wide ceiling");
    stop(first);
    stop(second);
    empty();
    printf("service-device: two live grants and role-wide ceiling passed\n");
#if TUNIX_IOMMU_RETIRE_TEST
    return quarantine();
#else
    return false;
#endif
}

extern "C" void service_device_after_manager() {
    const auto launch = start();
    stop(launch);
    empty();
    printf("service-device: controlled grant independent of legacy manager lifetime passed\n");
}
#endif

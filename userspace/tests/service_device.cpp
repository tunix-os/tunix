#include "../services/edu/device.hpp"
#include "../services/reference/client.hpp"
#include <tunix/service.h>
#include <tunix/ipc.h>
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

tunix_service_launch start() {
    tunix_service_launch launch{};
    const auto deadline = service_reference::monotonic_ns() + 5000000000;
    while (tunix_service_start_device(TU_ROLE_EDU, &launch)) {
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

#if TUNIX_IOMMU_RETIRE_TEST
bool quarantine() {
    printf("service-device: QEMU role retirement profile ready\n");
    fflush(stdout);
    char line[8]{};
    check(read(0, line, sizeof(line)) >= 1 && (line[0] == 'n' || line[0] == 'q'),
          "role retirement profile");
    if (line[0] == 'n') {
        return false;
    }
    const auto first = start();
    printf("service-device: QEMU role readback injection ready\n");
    fflush(stdout);
    check(read(0, line, sizeof(line)) >= 1 && line[0] == 'q', "role readback injection");
    check(!kill(first.pid, SIGKILL), "terminate role with uncertain hardware");
    int status;
    check(waitpid(first.pid, &status, 0) == first.pid && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL,
          "quarantined role collected");
    close(first.stop);
    close(first.scope);
    // Wait beyond the normal drain budget and let process retirement finish.
    const timespec delay{3, 0};
    nanosleep(&delay, nullptr);
    for (unsigned round = 0; round < 2; ++round) {
        const auto peer = start(); // Only the independent second device is reusable.
        tunix_service_launch excess{};
        check(tunix_service_start_device(TU_ROLE_EDU, &excess) == -1 && errno == EAGAIN,
              "quarantined role keeps its instance and budget charged");
        check(tunix_service_start(TU_ROLE_EDU) == -1 && errno == EAGAIN,
              "quarantine forbids even a grant-free third role");
        stop(peer);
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
    check(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD,
          "failed start publishes no child");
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

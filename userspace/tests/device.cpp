extern "C" int device_retirement_tests(int);
#include "../services/edu/device.hpp"
#include "../services/reference/client.hpp"
#include <tunix/ipc.h>
#include <sys/wait.h>
#include <string.h>

namespace {
using edu::call;
using edu::check;
using edu::request;

void collect(pid_t pid) {
    int status = 0;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "child exit");
}

int manager() {
    auto r = request(TUNIX_DEVICE_MANAGER);
    check(call(3, r), "manager bootstrap");
    const int manager = r.descriptors[0];
    r = request(TUNIX_DEVICE_LEASE);
    if (!call(manager, r)) {
        check(errno == ENOTSUP && !r.generation && !r.descriptors[0] && !r.descriptors[1],
              "group refusal publishes no authority");
        r = request(TUNIX_DEVICE_LEASE);
        r.id = 1;
        check(!call(manager, r) && errno == ENOTSUP && !r.generation && !r.descriptors[0],
              "merged sibling also refused");
        close(manager);
        return -1; // Only the host's explicit negative profile accepts this result.
    }
    const int supervisor = r.descriptors[0], ticket = r.descriptors[1];
    auto invalid = request(TUNIX_DEVICE_LEASE);
    check(!call(manager, invalid) && errno == EBUSY, "exclusive group busy");
    int stop[2], ready[2];
    const int scope = tunix_service_scope(0);
    check(scope >= 0 && !pipe(stop) && !pipe(ready), "service scope/pipes");
    const auto driver = fork();
    check(driver >= 0, "driver fork");
    if (!driver) {
        auto wrong = request(TUNIX_DEVICE_LEASE);
        wrong.id = 1;
        check(!call(manager, wrong), "inherited manager lacks authority");
        char values[4][16];
        const int fds[] = {ticket, scope, stop[0], ready[1]};
        for (unsigned i = 0; i < 4; ++i) {
            snprintf(values[i], sizeof(values[i]), "%d", fds[i]);
        }
        char* args[] = {const_cast<char*>("/bin/edu-driver"),
                        values[0],
                        values[1],
                        values[2],
                        values[3],
                        nullptr};
        execve(args[0], args, nullptr);
        check(false, "driver exec");
    }
    close(ticket);
    close(stop[0]);
    close(ready[1]);
    pollfd event{ready[0], POLLIN, 0};
    char byte = 0;
    check(poll(&event, 1, 5000) == 1 && read(ready[0], &byte, 1) == 1 && byte == 1,
          "driver readiness");
    close(ready[0]);
    for (unsigned shared = 0; shared < 2; ++shared) {
        service_reference::ServiceClient client;
        check(!(shared ? client.connect_shared(scope, "edu", 1, driver)
                       : client.connect(scope, "edu", 1, driver)),
              "authenticated EDU connection");
        uint8_t input[256];
        for (unsigned i = 0; i < sizeof(input); ++i) {
            input[i] = uint8_t(i ^ (shared ? 0x37 : 0x61));
        }
        service_reference::RequestToken token;
        service_reference::RequestResult result;
        check(!client.submit(service_reference::Operation::transform, input, sizeof(input),
                             sizeof(input), token) &&
                  !client.wait(token, result, service_reference::monotonic_ns() + 5000000000) &&
                  result.state == service_reference::RequestState::terminal &&
                  result.outcome == service_reference::Outcome::done &&
                  result.size == sizeof(input),
              "DMA-backed service reply");
        for (unsigned i = 0; i < sizeof(input); ++i) {
            check(result.data[i] == (input[i] ^ 0x5a), "DMA-backed reply bytes");
        }
        check(!client.release(token), "request release");
    }
    close(scope);
    close(stop[1]);
    collect(driver);
    const auto deadline = service_reference::monotonic_ns() + 5000000000;
    do {
        r = request(TUNIX_DEVICE_STATUS);
        check(call(supervisor, r), "supervisor status");
        if (r.state == TUNIX_DEVICE_RETIRED) {
            break;
        }
        timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    } while (service_reference::monotonic_ns() < deadline);
    check(r.state == TUNIX_DEVICE_RETIRED && !r.bytes, "owner-loss retirement");
    close(supervisor);
    const int orphan = device_retirement_tests(manager);
    close(manager);
    return orphan;
}
}

extern "C" void device_tests() {
    int report[2];
    check(!pipe(report), "manager report pipe");
    const auto child = fork();
    check(child >= 0, "manager fork");
    if (!child) {
        close(report[0]);
        const int orphan = manager();
        check(write(report[1], &orphan, sizeof(orphan)) == sizeof(orphan), "manager result");
        _exit(0);
    }
    close(report[1]);
    int orphan;
    check(read(report[0], &orphan, sizeof(orphan)) == sizeof(orphan), "manager result read");
    close(report[0]);
    collect(child);
    if (orphan > 0) {
        collect(orphan);
    }
    auto r = request(TUNIX_DEVICE_STATUS);
    if (orphan == -1) {
        const auto deadline = service_reference::monotonic_ns() + 5000000000;
        do {
            r = request(TUNIX_DEVICE_STATUS);
            check(call(3, r) && !r.bytes, "refused lease has no DMA arena");
            if (!r.argument) {
                break;
            }
            timespec delay{0, 1000000};
            nanosleep(&delay, nullptr);
        } while (service_reference::monotonic_ns() < deadline);
        check(!r.argument, "refused lease records reclaimed");
        close(3);
        printf("device-user: group isolation refusal and empty accounting passed\n");
        return;
    }
    check(call(3, r), "final device accounting");
#if TUNIX_IOMMU_RETIRE_TEST
    check(r.bytes == 8192 && r.argument == 1, "quarantine survives manager and driver collection");
    printf("device-user: retirement and retained quarantine tests passed\n");
#else
    check(!r.bytes && !r.argument, "all grant records reclaimed");
#endif
    close(3);
    printf("device-user: grant/copyout/ownership/retirement tests passed\n");
}

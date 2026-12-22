// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

extern "C" int device_retirement_tests(int);
extern "C" void device_queue_tests(int);
extern "C" bool service_device_tests();
extern "C" void service_device_after_manager();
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

void retired(int supervisor) {
    const auto deadline = service_reference::monotonic_ns() + 5000000000;
    do {
        auto r = request(TUNIX_DEVICE_STATUS);
        check(call(supervisor, r), "supervisor status");
        if (r.state == TUNIX_DEVICE_RETIRED) {
            check(!r.bytes, "owner-loss arena release");
            return;
        }
        timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    } while (service_reference::monotonic_ns() < deadline);
    check(false, "owner-loss retirement deadline");
}

void sibling_reuse(int manager, const tunix_device_catalog& candidate) {
    // The former selected function is now a blocked member of the same group.
    // The previous failed sibling lease may still have inert cleanup in flight.
    const auto deadline = service_reference::monotonic_ns() + 5000000000;
    auto r = edu::select(TUNIX_DEVICE_LEASE, candidate);
    while (!call(manager, r)) {
        check(errno == EBUSY && service_reference::monotonic_ns() < deadline,
              "multifunction group becomes reusable");
        timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
        r = edu::select(TUNIX_DEVICE_LEASE, candidate);
    }
    const int supervisor = r.descriptors[0], ticket = r.descriptors[1];
    const auto child = fork();
    check(child >= 0, "sibling driver fork");
    if (!child) {
        for (int fd = 3; fd < TU_OPEN_MAX; ++fd) {
            if (fd != ticket) {
                close(fd);
            }
        }
        edu::Device device;
        device.claim(ticket);
        uint8_t input[64], output[64];
        for (unsigned i = 0; i < sizeof(input); ++i) {
            input[i] = i ^ 0x73;
        }
        check(edu::Device::transform(&device, input, sizeof(input), output), "sibling DMA and IRQ");
        for (unsigned i = 0; i < sizeof(input); ++i) {
            check(output[i] == (input[i] ^ 0x5a), "sibling DMA bytes");
        }
        _exit(0);
    }
    close(ticket);
    collect(child);
    retired(supervisor);
    close(supervisor);
    printf(
        "device-user: multifunction group exclusion and alternate-function DMA/IRQ reuse passed\n");
}

int manager() {
    auto r = request(TUNIX_DEVICE_MANAGER);
    check(call(3, r), "manager bootstrap");
    const int manager = r.descriptors[0];
    const auto first = edu::catalog(manager);
    const auto second = edu::catalog(manager, first.epoch, first.record);
    check(first.record && second.record > first.record && first.policy && second.policy &&
              first.vendor == 0x1234 && first.device == 0x11e8 && first.dma_bytes == 8192 &&
              first.dma_objects == 1 && first.irq_routes == 1 &&
              !edu::catalog(manager, second.epoch, second.record).record,
          "bounded catalog exposes reviewed candidate profiles");
    r = edu::select(TUNIX_DEVICE_SCOPE, first);
    edu::failed_copy(manager, r);
    check(call(manager, r), "narrow manager view");
    const int scoped = r.descriptors[0];
    tunix_device_catalog stale{};
    stale.version = TUNIX_DEVICE_VERSION;
    stale.size = sizeof(stale);
    stale.epoch = first.epoch + 1;
    check(ioctl(scoped, TUNIX_DEVICE_CATALOG_IOCTL, &stale) == -1 && errno == EAGAIN,
          "stale enumeration rejected");
    stale.epoch = first.epoch;
    stale.reserved = 1;
    check(ioctl(scoped, TUNIX_DEVICE_CATALOG_IOCTL, &stale) == -1 && errno == EINVAL,
          "reserved catalog fields rejected");
    check(edu::catalog(scoped).record == first.record &&
              !edu::catalog(scoped, first.epoch, first.record).record,
          "narrow catalog hides other candidates");
    r = edu::select(TUNIX_DEVICE_SCOPE, second);
    check(!call(scoped, r) && errno == EPERM, "scope cannot widen");
    r = edu::select(TUNIX_DEVICE_LEASE, second);
    check(!call(scoped, r) && errno == EPERM, "scope cannot lease outside view");
    r = edu::select(TUNIX_DEVICE_LEASE, first);
    ++r.epoch;
    check(!call(scoped, r) && errno == EAGAIN, "stale catalog epoch rejected");
    r = edu::select(TUNIX_DEVICE_LEASE, first);
    ++r.policy;
    check(!call(scoped, r) && errno == ENOTSUP, "unreviewed policy rejected");
    printf("device-user: catalog identity and manager scope attenuation passed\n");
    r = edu::select(TUNIX_DEVICE_LEASE, first);
    if (!call(scoped, r)) {
        check(errno == ENOTSUP && !r.generation && !r.descriptors[0] && !r.descriptors[1],
              "group refusal publishes no authority");
        r = edu::select(TUNIX_DEVICE_LEASE, second);
        check(!call(manager, r) && errno == ENOTSUP && !r.generation && !r.descriptors[0],
              "merged sibling also refused");
        close(scoped);
        close(manager);
        return -1; // Only the host's explicit negative profile accepts this result.
    }
    const int supervisor = r.descriptors[0], ticket = r.descriptors[1];
    close(scoped);
    if (first.group == second.group) {
        auto sibling = edu::select(TUNIX_DEVICE_LEASE, second);
        check(!call(manager, sibling) && errno == EBUSY && !sibling.generation &&
                  !sibling.descriptors[0] && !sibling.descriptors[1],
              "blocked sibling belongs to the same exclusive group lease");
        printf("device-user: multifunction sibling lease denied without authority\n");
    }
    auto invalid = edu::select(TUNIX_DEVICE_LEASE, first);
    check(!call(manager, invalid) && errno == EBUSY, "exclusive group busy");
    int stop[2], ready[2];
    const int scope = tunix_service_scope(0);
    check(scope >= 0 && !pipe(stop) && !pipe(ready), "service scope/pipes");
    const auto driver = fork();
    check(driver >= 0, "driver fork");
    if (!driver) {
        tunix_device_catalog unauthorized{};
        unauthorized.version = TUNIX_DEVICE_VERSION;
        unauthorized.size = sizeof(unauthorized);
        check(ioctl(manager, TUNIX_DEVICE_CATALOG_IOCTL, &unauthorized) == -1 && errno == EPERM,
              "inherited manager cannot enumerate");
        auto wrong = edu::select(TUNIX_DEVICE_LEASE, second);
        check(!call(manager, wrong), "inherited manager lacks authority");
        char values[4][16];
        const int fds[] = {ticket, scope, stop[0], ready[1]};
        for (unsigned i = 0; i < 4; ++i) {
            snprintf(values[i], sizeof(values[i]), "%d", fds[i]);
        }
        char* args[] = {const_cast<char*>("/usr/libexec/drivers/edu-drv"),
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
    retired(supervisor);
    close(supervisor);
    if (first.group == second.group) {
        sibling_reuse(manager, second);
    }
    device_queue_tests(manager);
    const int orphan = device_retirement_tests(manager);
    close(manager);
    return orphan;
}
}

extern "C" void device_tests() {
    if (service_device_tests()) {
        return;
    }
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
    const unsigned expected = orphan ? 1 : 2;
    check(r.bytes == 8192 * expected && r.argument == expected,
          "quarantine survives manager and driver collection");
    printf(orphan == -2 ? "device-user: unit fault contained with one quarantined grant\n"
           : orphan     ? "device-user: retirement and retained quarantine tests passed\n"
                        : "device-user: unit fault contained with two quarantined grants\n");
#else
    check(!r.bytes && !r.argument, "all grant records reclaimed");
    service_device_after_manager();
#endif
    close(3);
    printf("device-user: grant/copyout/ownership/retirement tests passed\n");
}

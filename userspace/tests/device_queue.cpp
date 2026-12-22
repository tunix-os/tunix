// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../services/edu/device.hpp"
#include "../services/reference/client.hpp"

#if TUNIX_IOMMU_QUEUE_TEST
namespace {
using edu::call;
using edu::check;
using edu::request;

void send(int fd, char value) {
    check(write(fd, &value, 1) == 1, "queue barrier write");
}

void receive(int fd, char expected) {
    pollfd event{fd, POLLIN, 0};
    char value = 0;
    check(poll(&event, 1, 10000) == 1 && read(fd, &value, 1) == 1 && value == expected,
          "queue barrier read");
}

bool host(unsigned round, const char* phase, char expected) {
    printf("device-queue: QEMU %s ready round=%u\n", phase, round);
    fflush(stdout);
    pollfd event{0, POLLIN, 0};
    char line[8]{};
    check(poll(&event, 1, 10000) == 1 && read(0, line, sizeof(line)) >= 1 &&
              (line[0] == expected || (expected == 's' && line[0] == 'u')),
          "queue host barrier");
    return line[0] == 'u';
}

void retired(int supervisor) {
    const auto deadline = service_reference::monotonic_ns() + 8000000000;
    do {
        auto r = request(TUNIX_DEVICE_STATUS);
        check(call(supervisor, r), "queue supervisor status");
        if (r.state == TUNIX_DEVICE_RETIRED) {
            check(!r.bytes, "queue retirement releases arena");
            return;
        }
        check(r.state != TUNIX_DEVICE_QUARANTINED, "queue pressure is not hardware failure");
        timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    } while (service_reference::monotonic_ns() < deadline);
    check(false, "queue retirement deadline");
}

void dma(edu::Device& d) {
    uint8_t input[32], output[32];
    for (unsigned i = 0; i < sizeof(input); ++i) {
        input[i] = i ^ 0x39;
    }
    check(edu::Device::transform(&d, input, sizeof(input), output), "queue DMA/IRQ progress");
    for (unsigned i = 0; i < sizeof(input); ++i) {
        check(output[i] == (input[i] ^ 0x5a), "queue DMA canaries");
    }
}

void round(int manager, unsigned number) {
    struct Child {
        int supervisor, ticket, go[2], done[2];
        pid_t pid;
    } children[2]{};

    for (unsigned i = 0; i < 2; ++i) {
        auto& c = children[i];
        auto r = edu::lease_request(manager, i);
        check(call(manager, r), "queue lease");
        c.supervisor = r.descriptors[0];
        c.ticket = r.descriptors[1];
        check(!pipe(c.go) && !pipe(c.done), "queue pipes");
        c.pid = fork();
        check(c.pid >= 0, "queue driver fork");
        if (!c.pid) {
            for (int fd = 3; fd < TU_OPEN_MAX; ++fd) {
                if (fd != c.ticket && fd != c.go[0] && fd != c.done[1]) {
                    close(fd);
                }
            }
            edu::Device d;
            d.claim(c.ticket, i == 0);
            send(c.done[1], 'p');
            receive(c.go[0], 'a');
            if (i == 1) {
                auto before = request(TUNIX_DEVICE_STATUS);
                check(call(d.operating, before), "queue pre-activation status");
                for (unsigned attempt = 0; attempt < 2; ++attempt) {
                    r = request(TUNIX_DEVICE_ACTIVATE);
                    check(!call(d.operating, r) && errno == EAGAIN, "live queue retryable EAGAIN");
                    r = request(TUNIX_DEVICE_STATUS);
                    check(call(d.operating, r) && r.state == TUNIX_DEVICE_PREPARING &&
                              r.bytes == 8192 && r.generation == before.generation,
                          "queue rejection retains prepared grant without activation");
                    r = request(TUNIX_DEVICE_ARM);
                    check(!call(d.irq, r) && errno == EPERM, "queue rejection grants no IRQ arm");
                }
                send(c.done[1], 'b');
                receive(c.go[0], 'r');
                d.activate();
            }
            dma(d);
            send(c.done[1], 'd');
            receive(c.go[0], 'x');
            _exit(0);
        }
        close(c.ticket);
        close(c.go[0]);
        close(c.done[1]);
        receive(c.done[0], 'p');
    }
    const bool split = host(number, "stall", 's');
    send(children[1].go[1], 'a');
    receive(children[1].done[0], 'b');
    host(number, "full", 'f');
    // Existing mappings and IRQ routes operate while queue admission is closed.
    send(children[0].go[1], 'a');
    receive(children[0].done[0], 'd');
    auto r = request(TUNIX_DEVICE_REVOKE);
    check(call(children[0].supervisor, r), "queue revoke active peer");
    retired(children[0].supervisor);
    send(children[0].go[1], 'x');
    if (split) {
        // Engine 0's real retirement completed while engine 1 remains full and
        // stalled. The host checks both queues before releasing only engine 1.
        host(number, "independent", 'i');
    }
    send(children[1].go[1], 'r');
    receive(children[1].done[0], 'd');
    send(children[1].go[1], 'x');
    for (auto& c : children) {
        int status;
        check(waitpid(c.pid, &status, 0) == c.pid && status == 0, "queue driver collection");
        retired(c.supervisor);
        close(c.supervisor);
        close(c.go[1]);
        close(c.done[0]);
    }
    printf("device-queue: backpressure containment retry DMA/IRQ passed round=%u\n", number);
}
}

extern "C" void device_queue_tests(int manager) {
    for (unsigned i = 1; i <= 3; ++i) {
        round(manager, i);
    }
    printf("device-queue: live queue wraparound and recovery passed\n");
}
#else
extern "C" void device_queue_tests(int) {}
#endif

#include "protocol.hpp"
#include <tunix.h>
#include <tunix/capability.h>
#include <tunix/device.h>
#include <tunix/ipc.h>
#include <tunix/service.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

namespace {
using namespace raw_nic;

void check(bool okay, const char* text) {
    if (!okay) {
        printf("nic: FAILED %s errno=%d\n", text, errno);
        _exit(1);
    }
}

tunix_device_request request(unsigned operation) {
    tunix_device_request r{};
    r.version = TUNIX_DEVICE_VERSION;
    r.size = sizeof(r);
    r.operation = operation;
    return r;
}

uint64_t now() {
    timespec value{};
    clock_gettime(CLOCK_MONOTONIC, &value);
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

bool call(int fd, tunix_device_request& r) {
    return ioctl(fd, TUNIX_DEVICE_IOCTL, &r) == 0;
}

struct Rx {
    uint64_t address;
    uint16_t length, checksum;
    uint8_t status, errors;
    uint16_t special;
};

struct Tx {
    uint64_t address;
    uint16_t length;
    uint8_t cso, command, status, css;
    uint16_t special;
};

static_assert(sizeof(Rx) == 16 && sizeof(Tx) == 16);

struct Device {
    volatile uint32_t* registers;
    volatile uint8_t* arena;
    volatile Rx* rx;
    volatile Tx* tx;
    unsigned rx_head = 0, tx_tail = 0;
    int irq;
    uint64_t mac, interrupts = 0, sent = 0, received = 0;

    void initialize() {
        auto r = request(TUNIX_DEVICE_PREPARE);
        check(call(0, r) && r.bytes == 32768 && r.argument == 0x1000, "dedicated NIC arena");
        registers = reinterpret_cast<volatile uint32_t*>(r.mapping[0]);
        arena = reinterpret_cast<volatile uint8_t*>(r.mapping[1]);
        irq = r.descriptors[0];
        r = request(TUNIX_DEVICE_ACTIVATE);
        check(call(0, r), "NIC activation");
        r = request(TUNIX_DEVICE_NIC_INFO);
        check(call(0, r) && r.bytes == max_frame && r.argument && !(r.argument & 1),
              "NIC identity");
        mac = r.argument;
        rx = reinterpret_cast<volatile Rx*>(arena);
        tx = reinterpret_cast<volatile Tx*>(arena + 0x100);
        for (unsigned i = 0; i < 8; ++i) {
            rx[i].address = 0x1000 + 0x2000 + i * 2048;
            tx[i].address = 0x1000 + 0x6000;
            tx[i].status = 1;
        }
        registers[0x800 / 4] = 0x1000;
        registers[0x804 / 4] = 0;
        registers[0x808 / 4] = 128;
        registers[0x810 / 4] = 0;
        registers[0x1800 / 4] = 0x1100;
        registers[0x1804 / 4] = 0;
        registers[0x1808 / 4] = 128;
        registers[0x1810 / 4] = 0;
        registers[0x1818 / 4] = 0;
        registers[0x1828 / 4] = 0x01010000;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        registers[0x818 / 4] = 7;
        r = request(TUNIX_DEVICE_START_IO);
        check(call(0, r), "enable configured RX/TX queues");
    }

    bool wait_irq(uint64_t deadline) {
        if (now() >= deadline)
            return false;
        pollfd events[]{{irq, POLLIN, 0}, {4, POLLIN, 0}};
        int result;
        do {
            result = poll(events, 2, 100);
        } while (result < 0 && errno == EINTR);
        if (!result)
            return now() < deadline;
        if (result < 0 || events[1].revents || events[0].revents != POLLIN)
            return false;
        auto r = request(TUNIX_DEVICE_STATUS);
        if (!call(irq, r) || r.state != TUNIX_DEVICE_ACTIVE || !r.sequence)
            return false;
        ++interrupts;
        const auto sequence = r.sequence;
        r = request(TUNIX_DEVICE_ARM);
        r.argument = sequence;
        return call(irq, r);
    }

    bool transmit_frame(const uint8_t* bytes, unsigned size) {
        auto& descriptor = tx[tx_tail];
        if (!(descriptor.status & 1))
            return false;
        for (unsigned i = 0; i < size; ++i)
            arena[0x6000 + i] = bytes[i];
        descriptor.length = uint16_t(size);
        descriptor.command = 1 | 2 | 8; // EOP, insert FCS, report status.
        descriptor.status = 0;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        tx_tail = (tx_tail + 1) % 8;
        const auto deadline = now() + 3000000000;
        const auto before = interrupts;
        registers[0x1818 / 4] = tx_tail;
        while (!(descriptor.status & 1))
            if (!wait_irq(deadline))
                return false;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        while (interrupts == before)
            if (!wait_irq(deadline))
                return false;
        ++sent;
        return true;
    }

    unsigned receive_frame(uint8_t* bytes) {
        const auto deadline = now() + 3000000000;
        auto& descriptor = rx[rx_head];
        while (!(descriptor.status & 1))
            if (!wait_irq(deadline))
                return 0;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const auto size = descriptor.length;
        if (!(descriptor.status & 2) || descriptor.errors || size < 60 || size > max_frame)
            return 0;
        for (unsigned i = 0; i < size; ++i)
            bytes[i] = arena[0x2000 + rx_head * 2048 + i];
        descriptor.status = 0;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        registers[0x818 / 4] = rx_head;
        rx_head = (rx_head + 1) % 8;
        ++received;
        return size;
    }
};
}

extern "C" int main(int argc, char** argv, char** env) {
    if (tunix_service_role() != TU_ROLE_NIC)
        return 77;
    if (argc == 2 && !strcmp(argv[1], "--service-bootstrap")) {
        for (;;)
            pause();
    }
    check(argc == 3 && !strcmp(argv[1], "--service-device") && env && !*env && geteuid() == 2,
          "controlled NIC context");
    const uint64_t instance = strtoull(argv[2], nullptr, 10);
    check(instance != 0, "NIC instance");
    Device device{};
    device.initialize();
    const int listener = tunix_service_listen(3, "ethernet", SOCK_SEQPACKET | SOCK_NONBLOCK, 4);
    check(listener >= 0, "private NIC listener");
    close(3);
    check(!tunix_cap_enter(), "NIC confinement");
    const char ready = 1;
    check(write(5, &ready, 1) == 1, "NIC readiness");
    close(5);
    int client = -1;
    uint64_t last = 0;
    for (;;) {
        pollfd events[]{{4, POLLIN, 0}, {listener, POLLIN, 0}, {client, POLLIN, 0}};
        const auto count = poll(events, 3, -1);
        if (count < 0 && errno == EINTR)
            continue;
        check(count > 0, "NIC dispatcher poll");
        if (events[0].revents)
            break;
        if (events[1].revents & POLLIN) {
            const int accepted = tunix_service_accept(listener, SOCK_NONBLOCK);
            if (accepted >= 0) {
                ucred peer{};
                socklen_t bytes = sizeof(peer);
                if (client >= 0 || getsockopt(accepted, SOL_SOCKET, SO_PEERCRED, &peer, &bytes) ||
                    bytes != sizeof(peer) || peer.uid != 0)
                    close(accepted);
                else {
                    client = accepted;
                    last = 0;
                }
            }
        }
        if (client < 0 || !events[2].revents)
            continue;
        uint8_t message[max_message];
        iovec vector{message, sizeof(message)};
        msghdr msg{};
        msg.msg_iov = &vector;
        msg.msg_iovlen = 1;
        const auto bytes = recvmsg(client, &msg, MSG_DONTWAIT);
        if (bytes < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        Header h{};
        if (bytes <= 0 || msg.msg_flags || !decode(message, size_t(bytes), h) ||
            (h.operation & reply) || h.instance != instance || h.sequence <= last) {
            close(client);
            client = -1;
            continue;
        }
        last = h.sequence;
        auto* payload = message + header_size;
        if (h.operation == info) {
            put(payload, device.mac, 6);
            put(payload + 6, max_frame, 2);
            h.bytes = 8;
        } else if (h.operation == transmit) {
            // A failed wait is an uncertain hardware outcome: exit and let the
            // kernel revoke/retire the entire grant. Never recycle it as success.
            if (!device.transmit_frame(payload, h.bytes))
                break;
            h.bytes = 0;
        } else {
            h.bytes = device.receive_frame(payload);
            if (!h.bytes)
                break;
        }
        h.operation |= reply;
        encode(message, h);
        if (send(client, message, header_size + h.bytes, MSG_NOSIGNAL) !=
            ssize_t(header_size + h.bytes)) {
            close(client);
            client = -1;
        }
    }
    auto r = request(TUNIX_DEVICE_REVOKE);
    (void)call(0, r);
    printf("nic: raw service stopped TX=%llu RX=%llu IRQ=%llu\n", (unsigned long long)device.sent,
           (unsigned long long)device.received, (unsigned long long)device.interrupts);
    return 0;
}

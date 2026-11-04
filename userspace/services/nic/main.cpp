#include "protocol.hpp"
#include "e1000_queue.hpp"
#include "shared.hpp"
#include <tunix.h>
#include <tunix/capability.h>
#include <tunix/device.h>
#include <tunix/ipc.h>
#include <tunix/service.h>
#include <tunix/network_service.h>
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

struct Device {
    E1000Queue queue;
    int irq;
    uint64_t mac, interrupts = 0, sent = 0, received = 0;

    void initialize() {
        auto r = request(TUNIX_DEVICE_PREPARE);
        check(call(0, r) && r.bytes == 32768 && r.argument == 0x1000, "dedicated NIC arena");
        auto* registers = reinterpret_cast<volatile uint32_t*>(r.mapping[0]);
        auto* arena = reinterpret_cast<volatile uint8_t*>(r.mapping[1]);
        irq = r.descriptors[0];
        r = request(TUNIX_DEVICE_ACTIVATE);
        check(call(0, r), "NIC activation");
        r = request(TUNIX_DEVICE_NIC_INFO);
        check(call(0, r) && r.bytes == max_frame && r.argument && !(r.argument & 1),
              "NIC identity");
        mac = r.argument;
        queue.initialize(registers, arena);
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
        const auto deadline = now() + 3000000000;
        const auto before = interrupts;
        if (!queue.submit(sent + 1, bytes, size))
            return false;
        E1000Queue::Result result{};
        while (!queue.reap(result))
            if (!wait_irq(deadline))
                return false;
        if (result.error || result.request != sent + 1 || result.length != size)
            return false;
        while (interrupts == before)
            if (!wait_irq(deadline))
                return false;
        ++sent;
        return true;
    }

    unsigned receive_frame(uint8_t* bytes) {
        const auto deadline = now() + 3000000000;
        unsigned size = 0;
        for (;;) {
            const auto result = queue.receive(bytes, size);
            if (result == E1000Queue::Receive::frame)
                break;
            if (result == E1000Queue::Receive::malformed || !wait_irq(deadline))
                return 0;
        }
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
    bool delegated_client = false, shared_client = false;
    Shared shared(instance);
    uint64_t last = 0;
    for (;;) {
        if (shared_client && !shared.tick(device.queue)) break;
        if (shared_client && client >= 0 && !shared.flush(client)) break;
        pollfd events[]{{4, POLLIN, 0}, {listener, POLLIN, 0},
                         {client, short((!shared_client || shared.input() ? POLLIN : 0) |
                                        (shared_client && shared.output() ? POLLOUT : 0)), 0},
                         {shared_client ? device.irq : -1, POLLIN, 0}};
        const auto count = poll(events, 4, -1);
        if (count < 0 && errno == EINTR)
            continue;
        check(count > 0, "NIC dispatcher poll");
        if (events[0].revents)
            break;
        if (events[3].revents) {
            auto status = request(TUNIX_DEVICE_STATUS);
            if (!call(device.irq, status) || status.state != TUNIX_DEVICE_ACTIVE || !status.sequence) break;
            const auto sequence = status.sequence;
            status = request(TUNIX_DEVICE_ARM); status.argument = sequence;
            if (!call(device.irq, status)) break;
            ++device.interrupts;
        }
        if (events[1].revents & POLLIN) {
            const int accepted = tunix_service_accept(listener, SOCK_NONBLOCK);
            if (accepted >= 0) {
                ucred peer{};
                socklen_t bytes = sizeof(peer);
                tunix_service_peer delegation{};
                socklen_t delegation_bytes = sizeof(delegation);
                const bool authorized =
                    !getsockopt(accepted, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &delegation,
                                &delegation_bytes) &&
                    delegation_bytes == sizeof(delegation) && delegation.role == TU_ROLE_NETWORK &&
                    delegation.flags == TUNIX_SERVICE_PEER_DELEGATED && delegation.incarnation &&
                    delegation.image && delegation.provider == instance;
                if (client >= 0 || getsockopt(accepted, SOL_SOCKET, SO_PEERCRED, &peer, &bytes) ||
                    bytes != sizeof(peer) || (peer.uid != 0 && !authorized))
                    close(accepted);
                else {
                    client = accepted;
                    delegated_client = authorized;
                    shared_client = false;
                    last = 0;
                }
            }
        }
        if (client < 0 || !(events[2].revents & (POLLIN | POLLHUP | POLLERR)) ||
            (shared_client && !shared.input()))
            continue;
        uint8_t message[max_message];
        iovec vector{message, sizeof(message)};
        alignas(cmsghdr) uint8_t ancillary[CMSG_SPACE(4 * sizeof(int))]{};
        msghdr msg{};
        msg.msg_iov = &vector;
        msg.msg_iovlen = 1;
        msg.msg_control = ancillary;
        msg.msg_controllen = sizeof(ancillary);
        const auto bytes = recvmsg(client, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (bytes < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        int handles[4]{}; unsigned handle_count = 0;
        for (auto* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len < CMSG_LEN(0)) {
                msg.msg_flags |= MSG_CTRUNC; continue;
            }
            const auto count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (unsigned i = 0; i < count; ++i) {
                int fd; memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof(fd));
                if (handle_count < 4) handles[handle_count++] = fd;
                else { close(fd); msg.msg_flags |= MSG_CTRUNC; }
            }
        }
        const bool shared_record = delegated_client && bytes > 0 &&
            ((bytes == 1 && message[0] == 0) || (bytes >= 4 && get(message, 4) == network::nic::version));
        if (shared_record && !msg.msg_flags) {
            shared_client = true;
            const bool okay = shared.control(client, message, size_t(bytes), handles, handle_count);
            for (unsigned i = 0; i < handle_count; ++i) close(handles[i]);
            if (!okay) break; // Unknown retirement keeps backing until kernel grant revocation.
            continue;
        }
        for (unsigned i = 0; i < handle_count; ++i) close(handles[i]);
        if (shared_client && (shared.active() || bytes > 0 || msg.msg_flags)) break;
        Header h{};
        if (bytes <= 0 || handle_count || msg.msg_flags || !decode(message, size_t(bytes), h) ||
            (h.operation & reply) || h.instance != instance || h.sequence <= last) {
            close(client);
            client = -1;
            shared_client = false;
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
    printf("nic: shared TX=%llu RX=%llu drops=%llu peak-TX=%u\n",
           (unsigned long long)shared.tx, (unsigned long long)shared.rx,
           (unsigned long long)shared.dropped, shared.peak_tx);
    auto r = request(TUNIX_DEVICE_REVOKE);
    if (call(0, r)) shared.retired();
    printf("nic: raw service stopped TX=%llu RX=%llu IRQ=%llu\n", (unsigned long long)device.sent,
           (unsigned long long)device.received, (unsigned long long)device.interrupts);
    return 0;
}

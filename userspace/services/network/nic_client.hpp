// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "nic_mappings.hpp"
#include "profile.hpp"
#include "../nic/protocol.hpp"
#include <tunix/ipc.h>
#include <tunix/service.h>
#include <sys/socket.h>
#include <poll.h>
#include <string.h>
#include <time.h>
#include <stdio.h>

#ifndef TUNIX_NIC_SHARED_EVENTS
#define TUNIX_NIC_SHARED_EVENTS 1
#endif

#ifndef TUNIX_NIC_QUEUE_ENTRIES
#define TUNIX_NIC_QUEUE_ENTRIES 0
#endif

namespace network::nic {
static_assert(!TUNIX_NIC_QUEUE_ENTRIES ||
              (TUNIX_NIC_QUEUE_ENTRIES >= min_entries && TUNIX_NIC_QUEUE_ENTRIES <= max_entries &&
               !(TUNIX_NIC_QUEUE_ENTRIES & (TUNIX_NIC_QUEUE_ENTRIES - 1))));

/** One owner per connection. Control RPCs use absolute deadlines and never replay
 * submitted operations on timeout. Data/CQ cursors remain caller-owned; a lost
 * connection means unknown outcomes until whole-queue retirement is established.
 */
class Client {
    uint64_t sequence_[2]{};
    tunix::service::DirectionalEvent notification_;
    uint64_t last_notice_{};

public:
    Client() = default;
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    int fd = -1;
    uint64_t mac{};
    unsigned groups = 1;
    bool tso = false;
    Mappings lanes[2];

    static uint64_t now() {
        auto* counters = profile::active;
        profile::Stamp begin{};
        if (counters)
            begin = profile::stamp();
        timespec t{};
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (counters) {
            ++counters->values[profile::clocks];
            profile::elapsed(*counters, profile::clock_ticks, begin, profile::stamp());
        }
        return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
    }

    bool wait(short events, uint64_t deadline) {
        for (;;) {
            const auto time = now();
            if (time >= deadline) {
                errno = ETIMEDOUT;
                return false;
            }
            pollfd event{fd, events, 0};
            const int result = poll(&event, 1, int((deadline - time + 999999) / 1000000));
            if (result > 0)
                return true;
            if (result < 0 && errno != EINTR)
                return false;
        }
    }

    /// One outstanding RPC. Drain CQs before DRAIN or hand their consumption to
    /// another joined local owner while waiting; this function reads control only.
    int rpc(unsigned lane, ControlOperation operation, const void* payload = nullptr,
            unsigned bytes = 0, int handle = -1, Statistics* statistics = nullptr) {
        const auto deadline = now() + 5000000000;
        uint8_t wire[sizeof(Control) + sizeof(Setup)]{};
        Control header{version, operation, 0, ++sequence_[lane], lanes[lane].identity(),
                       bytes,   0,         {}};
        memcpy(wire, &header, sizeof(header));
        if (bytes)
            memcpy(wire + sizeof(header), payload, bytes);
        alignas(cmsghdr) uint8_t ancillary[CMSG_SPACE(sizeof(int))]{};
        iovec vector{wire, sizeof(header) + bytes};
        msghdr message{};
        message.msg_iov = &vector;
        message.msg_iovlen = 1;
        if (handle >= 0) {
            message.msg_control = ancillary;
            message.msg_controllen = sizeof(ancillary);
            auto* c = CMSG_FIRSTHDR(&message);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(c), &handle, sizeof(handle));
        }
        for (;;) {
            const auto result = sendmsg(fd, &message, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (result == ssize_t(vector.iov_len))
                break;
            if (result >= 0 || (errno != EAGAIN && errno != EINTR) || !wait(POLLOUT, deadline))
                return -1;
        }
        for (;;) {
            const auto result = recv(fd, wire, sizeof(wire), MSG_DONTWAIT);
            if (result == 1 && !wire[0])
                continue;
            if (result < 0 && (errno == EAGAIN || errno == EINTR)) {
                if (!wait(POLLIN, deadline))
                    return -1;
                continue;
            }
            Control reply{};
            if (result < ssize_t(sizeof(reply))) {
                errno = EIO;
                return -1;
            }
            memcpy(&reply, wire, sizeof(reply));
            const size_t payload = statistics && !reply.error ? sizeof(*statistics) : 0;
            if (result != ssize_t(sizeof(reply) + payload) || reply.error > INT32_MAX ||
                reply.abi_version != version || reply.operation != operation || reply.flags != 1 ||
                reply.request != header.request || reply.payload_bytes != payload ||
                reply.reserved[0] || reply.reserved[1] ||
                memcmp(&reply.identity, &header.identity, sizeof(Identity))) {
                errno = EIO;
                return -1;
            }
            if (statistics && !reply.error)
                memcpy(statistics, wire + sizeof(reply), sizeof(*statistics));
            return int(reply.error);
        }
    }

    bool open(int scope, uint64_t* tokens = nullptr, unsigned index = 0, unsigned group = 0,
              unsigned entries = TUNIX_NIC_QUEUE_ENTRIES, bool discover = true,
              bool shared = TUNIX_NIC_SHARED_EVENTS) {
        tunix_service_endpoint provider{};
        if (tunix_service_query(scope, &provider)) {
            dprintf(2, "network-srv: query scope=%d errno=%d\n", scope, errno);
            return false;
        }
        fd = tunix_service_connect(scope, "ethernet", SOCK_NONBLOCK);
        if (fd < 0) {
            dprintf(2, "network-srv: connect scope=%d errno=%d\n", scope, errno);
            return false;
        }
        uint8_t wire[raw_nic::header_size + 24]{};
        const auto opening = entries    ? raw_nic::queue_open
                             : discover ? raw_nic::queue_capabilities
                                        : raw_nic::queue_geometry;
        raw_nic::Header query{opening, provider.instance, 1, 4, 0};
        raw_nic::encode(wire, query);
        raw_nic::put(wire + raw_nic::header_size, group, 4);
        if (send(fd, wire, raw_nic::header_size + 4, MSG_NOSIGNAL) != raw_nic::header_size + 4 ||
            !wait(POLLIN, now() + 5000000000)) {
            dprintf(2, "network-srv: raw query send/wait errno=%d\n", errno);
            return false;
        }
        const auto bytes = recv(fd, wire, sizeof(wire), 0);
        if (bytes == 0 && opening == raw_nic::queue_capabilities) {
            // Legacy peer closed an unknown opening command. No mapping or
            // queue operation has been published on this connection.
            close(fd);
            fd = -1;
            return open(scope, tokens, index, group, entries, false, shared);
        }
        if (bytes <= 0 || !raw_nic::decode(wire, size_t(bytes), query) || query.error ||
            query.operation != (opening | raw_nic::reply) || query.instance != provider.instance ||
            query.sequence != 1) {
            dprintf(2, "network-srv: raw query receive bytes=%ld errno=%d\n", long(bytes), errno);
            return false;
        }
        tso = opening == raw_nic::queue_capabilities &&
              (raw_nic::get(wire + raw_nic::header_size + 16, 8) & tcp4_segmentation);
        mac = raw_nic::get(wire + raw_nic::header_size, 6);
        groups = raw_nic::get(wire + raw_nic::header_size + 8, 2);
        if (!groups || group >= groups ||
            raw_nic::get(wire + raw_nic::header_size + 10, 2) != group ||
            (entries && raw_nic::get(wire + raw_nic::header_size + 12, 4)))
            return false;
        for (unsigned i = 0; i < 2; ++i) {
            const unsigned depth =
                entries ? entries : raw_nic::get(wire + raw_nic::header_size + 12 + 2 * i, 2);
            if (depth < min_entries || depth > max_entries || (depth & (depth - 1)))
                return false;
            if (lanes[i].create(scope, i + 1, depth)) {
                dprintf(2, "network-srv: create queue %u errno=%d\n", i, errno);
                return false;
            }
            Setup setup{depth,
                        i + 1,
                        1514,
                        depth,
                        (!i && shared ? shared_notifications : 0) |
                            (!i && tso ? tcp4_segmentation : 0),
                        0};
            if (tokens && !i) {
                const auto own = lanes[i].value.identity;
                __atomic_store_n(&tokens[index], own, __ATOMIC_RELEASE);
                const auto deadline = now() + 5000000000;
                uint64_t foreign;
                while (!(foreign = __atomic_load_n(&tokens[1 - index], __ATOMIC_ACQUIRE))) {
                    if (now() >= deadline)
                        return false;
                    const timespec delay{0, 1000000};
                    nanosleep(&delay, nullptr);
                }
                lanes[i].value.identity = foreign;
                const auto denied = rpc(i, ControlOperation::setup, &setup, sizeof(setup));
                lanes[i].value.identity = own;
                sequence_[i] = 0; // The denied foreign identity never started this queue.
                if (denied != EPERM)
                    return false;
                dprintf(2, "network-srv: foreign NIC queue enrollment refused\n");
            }
            const auto error = rpc(i, ControlOperation::setup, &setup, sizeof(setup));
            if (error) {
                dprintf(2, "network-srv: attach queue %u error=%d errno=%d\n", i, error, errno);
                return false;
            }
        }
        if (shared)
            notification_.bind(lanes[0].notice(1), lanes[0].notice(2));
        return true;
    }

    tunix::service::DirectionalEvent& notification() {
        return notification_;
    }

    bool kick() {
        if (profile::active)
            ++profile::active->values[profile::kicks];
        if (notification_.active()) {
            const auto before = notification_.wakes;
            const auto error = notification_.publish();
            if (profile::active)
                profile::active->values[profile::nic_wakes] += notification_.wakes - before;
            return !error;
        }
        const char hint = 0;
        ssize_t result;
        do {
            result = send(fd, &hint, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
        } while (result < 0 && errno == EINTR);
        // Retrying an interrupted advisory byte cannot replay a data request:
        // SQ identities and completion ledgers remain authoritative.
        // A full channel already carries a wakeup; the server scans before sleeping.
        return result == 1 || (result < 0 && errno == EAGAIN);
    }

    bool notified(uint64_t deadline) {
        if (notification_.active()) {
            for (;;) {
                notification_.capture();
                if (notification_.predicate().expected != last_notice_) {
                    last_notice_ = notification_.predicate().expected;
                    return true;
                }
                if (notification_.arm())
                    return false;
                auto spec = notification_.predicate();
                pollfd control{fd, POLLIN, 0};
                tunix_event_wait_many request{
                    2, sizeof(request), uintptr_t(&spec), 1, uintptr_t(&control), 1, 0, deadline, 0,
                    0};
                const int result = tunix_wait_events_many(&request);
                notification_.disarm();
                if (result < 0 && errno == EINTR)
                    continue;
                if (result < 0 || control.revents)
                    return false;
                if (!request.event_ready) {
                    errno = ETIMEDOUT;
                    return false;
                }
            }
        }
        char byte;
        for (;;) {
            const auto result = recv(fd, &byte, 1, MSG_DONTWAIT);
            if (result == 1)
                return !byte;
            if (result >= 0 || (errno != EAGAIN && errno != EINTR))
                return false;
            if (!wait(POLLIN, deadline))
                return false;
        }
    }

    // Stop/join local users first. Peer mappings retain their own backing pins;
    // release never reports a transmitted request as cancelled or replayable.
    void abandon() {
        if (fd >= 0)
            close(fd);
        fd = -1;
        notification_.bind(nullptr, nullptr);
        for (auto& lane : lanes)
            lane.release();
    }

    bool close_clean() {
        for (unsigned i = 0; i < 2; ++i) {
            if (rpc(i, ControlOperation::close))
                return false;
            lanes[i].release();
            if (!i)
                notification_.bind(nullptr, nullptr);
        }
        if (shutdown(fd, SHUT_WR))
            return false;
        const auto deadline = now() + 5000000000;
        uint8_t wire[sizeof(Control)];
        for (;;) {
            const auto result = recv(fd, wire, sizeof(wire), MSG_DONTWAIT);
            if (!result)
                break;
            if (result == 1 && !wire[0])
                continue;
            if (result >= 0 || (errno != EAGAIN && errno != EINTR) || !wait(POLLIN, deadline))
                return false;
        }
        close(fd);
        fd = -1;
        return true;
    }
};
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Host-only nonblocking transport adapter for the production transaction engine.
// This is qualification infrastructure, not the network-srv socket implementation.
#include "userspace/services/network/resolver/transaction.hpp"
#include "userspace/services/network/resolver/answer.hpp"
#include "userspace/services/network/resolver/pending.hpp"
#include "userspace/services/network/resolver/tcp_frame.hpp"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <poll.h>
#include <errno.h>
#include <stdlib.h>
#include <assert.h>
#include <chrono>
#include <optional>
#include <stdio.h>

using namespace network::resolver;

namespace {
uint64_t now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct Random {
    uint32_t operator()() {
        uint32_t value;
        // Host test entropy only; native integration uses Tunix's CSPRNG.
        assert(getentropy(&value, sizeof(value)) == 0);
        return value;
    }
};

struct Io {
    int fd = -1;
    Attempt key;
    Server server;
    Transport transport{};
    bool connecting{}, completed{};
    unsigned starts{}, stops{};
    Resolution result{};
    unsigned rcode{};
    uint8_t tx[284]{};
    size_t tx_size{}, tx_at{};
    uint8_t message[65535]{};
    std::optional<TcpFrame> frame;
    AnswerWorkspace workspace;
    Selection selection;
    Pending<4, 8>* registry{};
    uint64_t group{};

    Submission start(Attempt attempt, Transport mode, const Server& target, View query) {
        assert(fd == -1 && query.size <= 282);
        const int opened = socket(
            AF_INET,
            (mode == Transport::udp ? SOCK_DGRAM : SOCK_STREAM) | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (opened < 0)
            return Submission::failed;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(target.address);
        address.sin_port = htons(target.port);
        const auto connected =
            connect(opened, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        if (connected && errno != EINPROGRESS) {
            close(opened);
            return Submission::failed;
        }
        fd = opened;
        key = attempt;
        server = target;
        transport = mode;
        connecting = connected != 0;
        tx_at = 0;
        ++starts;
        if (mode == Transport::tcp) {
            tx[0] = query.size >> 8;
            tx[1] = query.size;
            memcpy(tx + 2, query.data, query.size);
            tx_size = query.size + 2;
            frame.emplace(message, sizeof(message));
        } else {
            memcpy(tx, query.data, query.size);
            tx_size = query.size;
        }
        return Submission::accepted;
    }

    void stop(Attempt attempt) {
        assert(fd >= 0 && attempt == key);
        close(fd);
        fd = -1;
        ++stops;
        frame.reset();
    }

    Acceptance classify(const Response& response) {
        const auto result = select_answer(response, workspace, selection);
        if (result == SelectionStatus::capacity)
            return Acceptance::capacity;
        return result == SelectionStatus::okay ? Acceptance::accept : Acceptance::next_server;
    }

    void complete(uint64_t request, Resolution outcome, const Response* response) {
        assert(request && !completed);
        completed = true;
        result = outcome;
        if (outcome == Resolution::answer) {
            assert(response);
            rcode = response->rcode;
            const auto& result = selection.answer;
            assert(result.kind == AnswerKind::nxdomain ||
                   (result.kind == AnswerKind::positive && result.count == 1));
            if (result.kind == AnswerKind::positive) {
                const uint8_t expected[]{192, 0, 2, 42};
                assert(!memcmp(result.addresses[0], expected, 4));
            }
        } else
            assert(!response);
        if (registry)
            assert(registry->finish(group, outcome, response ? &selection.answer : nullptr, now()));
    }

    void turn(Transaction& transaction) {
        if (fd < 0)
            return;
        pollfd p{fd, short(POLLIN | ((connecting || tx_at < tx_size) ? POLLOUT : 0)), 0};
        const auto polled = poll(&p, 1, 5);
        if (polled < 0) {
            assert(errno == EINTR);
            return;
        }
        if (!polled)
            return;
        if (connecting && p.revents & (POLLOUT | POLLERR | POLLHUP)) {
            int error = 0;
            socklen_t length = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) || error) {
                transaction.failed(key, now(), *this);
                return;
            }
            connecting = false;
        }
        if (!connecting && tx_at < tx_size && (p.revents & POLLOUT)) {
            const auto sent = send(fd, tx + tx_at, tx_size - tx_at, MSG_NOSIGNAL);
            if (sent < 0) {
                if (errno == EAGAIN || errno == EINTR)
                    return;
                transaction.failed(key, now(), *this);
                return;
            }
            if (transport == Transport::udp && size_t(sent) != tx_size) {
                transaction.failed(key, now(), *this);
                return;
            }
            tx_at += size_t(sent);
        }
        if (!(p.revents & (POLLIN | POLLERR | POLLHUP)))
            return;
        uint8_t input[2048];
        const auto received = recv(fd, input, sizeof(input), 0);
        if (received < 0) {
            if (errno == EAGAIN || errno == EINTR)
                return;
            transaction.failed(key, now(), *this);
            return;
        }
        if (transport == Transport::udp) {
            // Connected UDP filters foreign endpoints; identity is socket-bound.
            transaction.receive(key, transport, server, {input, size_t(received)}, now(), *this);
            return;
        }
        if (!received) {
            transaction.failed(key, now(), *this);
            return;
        }
        size_t at = 0;
        while (at < size_t(received)) {
            size_t used = 0;
            const auto state = frame->feed({input + at, size_t(received) - at}, used);
            at += used;
            if (state == TcpFrame::State::malformed || state == TcpFrame::State::capacity) {
                transaction.failed(key, now(), *this);
                return;
            }
            if (state == TcpFrame::State::complete) {
                transaction.receive(key, transport, server, frame->message(), now(), *this);
                if (fd < 0)
                    return; // Completion/retry retired this frame/socket.
                assert(frame->release());
            } else
                assert(used);
        }
    }
};

struct SharedCallbacks {
    Resolution results[5]{};
    unsigned replies{}, discards{}, stops{};
    uint64_t stop_group{};

    void reply(uint64_t client, uint64_t request, Resolution result, const Answer* value) {
        assert(client >= 1 && client <= 4 && request == 1);
        results[client] = result;
        ++replies;
        if (result == Resolution::answer)
            assert(value && value->addresses[0][3] == 42);
        else
            assert(!value);
    }

    void discard(uint64_t client, uint64_t request) {
        assert(client == 4 && request == 1);
        ++discards;
    }

    void stop(uint64_t group) {
        ++stops;
        stop_group = group;
    }
};

void shared_lookup(const Server* servers) {
    Pending<4, 8> pending;
    SharedCallbacks callbacks;
    LookupKey lookup{{1, 2, 3}, {}, Type::a, 1};
    assert(Name::parse("shared.example", 14, lookup.name));
    const auto begin = now();
    const auto first = pending.join(lookup, {1, 1, begin + 20000000}, begin);
    assert(first.status == Admission::created);
    for (uint64_t client = 2; client <= 4; ++client) {
        const auto joined = pending.join(lookup, {client, 1, begin + 3000000000}, begin);
        assert(joined.status == Admission::joined && joined.group == first.group);
    }
    assert(pending.cancel(3, 1, begin) && pending.detach(4) == 1);
    Transaction tx;
    Io io;
    Random random;
    io.registry = &pending;
    io.group = first.group;
    RetryPolicy policy;
    policy.retry_ns = 500000000;
    policy.retry_cap_ns = 1000000000;
    policy.timeout_ns = 3000000000;
    assert(tx.begin(100, lookup.name, lookup.type, servers, 2, policy, begin));
    bool retired = false;
    while (pending.groups()) {
        assert(now() - begin < 5000000000);
        tx.drive(now(), io, random);
        io.turn(tx);
        const auto progress = pending.poll(now(), callbacks);
        assert(progress.replied <= 16 && !callbacks.stops);
        if (tx.done() && !retired) {
            assert(pending.wire_retired(first.group));
            retired = true;
        }
    }
    assert(retired && io.starts == 1 && io.stops == 1 && !pending.waiters());
    assert(callbacks.replies == 3 && callbacks.discards == 1);
    assert(callbacks.results[1] == Resolution::timeout &&
           callbacks.results[2] == Resolution::answer &&
           callbacks.results[3] == Resolution::cancelled);
    puts("DNS peers: four waiters, one wire lookup, independent timeout/cancel/detach passed");
}

void abandoned_lookup(const Server* servers) {
    Pending<4, 8> pending(100);
    SharedCallbacks callbacks;
    LookupKey lookup{{1, 2, 3}, {}, Type::a, 1};
    assert(Name::parse("abandon.example", 15, lookup.name));
    const auto begin = now();
    const auto first = pending.join(lookup, {1, 1, begin + 3000000000}, begin);
    assert(first.status == Admission::created &&
           pending.join(lookup, {2, 1, begin + 3000000000}, begin).status == Admission::joined);
    Transaction tx;
    Io io;
    Random random;
    io.registry = &pending;
    io.group = first.group;
    assert(tx.begin(101, lookup.name, lookup.type, servers, 2, RetryPolicy{}, begin));
    tx.drive(now(), io, random);
    io.turn(tx);
    assert(io.tx_at == io.tx_size);
    assert(pending.cancel(1, 1, now()) && pending.cancel(2, 1, now()));
    while (!callbacks.stops) {
        assert(now() - begin < 1000000000);
        pending.poll(now(), callbacks);
    }
    assert(callbacks.stop_group == first.group && pending.groups() == 1);
    // Consume queued control after poll returns, never recursively in stop().
    assert(tx.cancel(io));
    assert(pending.wire_retired(first.group));
    while (pending.waiters())
        pending.poll(now(), callbacks);
    assert(!pending.groups() && callbacks.replies == 2 && io.starts == 1 && io.stops == 1);
    puts("DNS peers: last-waiter cancellation and acknowledged producer retirement passed");
}

}

int main(int argc, char** argv) {
    assert(argc == 3);
    const Server servers[]{{0x7f000001, uint16_t(atoi(argv[1])), 0, 0},
                           {0x7f000001, uint16_t(atoi(argv[2])), 0, 0}};
    const char* cases[]{"plain.example",     "tc.example",    "edns.example",  "failover.example",
                        "malformed.example", "eof.example",   "nx.example",    "referral.example",
                        "poison.example",    "alias.example", "large.example", "drop.example"};
    uint64_t request = 1;
    for (const auto* text : cases) {
        Name name;
        assert(Name::parse(text, strlen(text), name));
        Transaction transaction;
        Io io;
        Random random;
        RetryPolicy policy;
        policy.retry_ns = 150000000;
        policy.retry_cap_ns = 300000000;
        policy.timeout_ns = 2000000000;
        policy.rounds = 2;
        assert(transaction.begin(request++, name, Type::a, servers, 2, policy, now()));
        const auto bound = now() + 4000000000;
        while (!transaction.done()) {
            assert(now() < bound);
            transaction.drive(now(), io, random);
            io.turn(transaction);
            if (io.fd < 0 && !transaction.done()) {
                // A ready retry is local work; it must not wait for another edge.
                assert(transaction.next_deadline() == 0);
            }
        }
        assert(io.completed && io.fd == -1 && io.starts == io.stops);
        assert(io.result ==
               (!strcmp(text, "drop.example") ? Resolution::timeout : Resolution::answer));
        assert(io.rcode == (!strcmp(text, "nx.example") ? 3u : 0u));
        printf("DNS peer: %s attempts=%u retired=%u passed\n", text, io.starts, io.stops);
    }
    shared_lookup(servers);
    abandoned_lookup(servers);
}

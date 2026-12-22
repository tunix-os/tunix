// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/resolver/transaction.hpp"
#include <assert.h>
#include <stdio.h>

using namespace network::resolver;

namespace {
struct Random {
    uint32_t value = 91;
    unsigned calls{};

    uint32_t operator()() {
        ++calls;
        return value = value * 1664525u + 1013904223u;
    }
};

struct Io {
    struct Sent {
        Attempt key;
        Transport transport;
        Server server;
        uint8_t bytes[282]{};
        size_t size{};
        bool live{};
    } sent[128];

    unsigned count{}, starts{}, stops{}, completions{};
    Submission submission = Submission::accepted;
    Acceptance decision = Acceptance::accept;
    Resolution resolution{};
    uint64_t completed_request{};
    Attempt offered;
    uint8_t response[512]{};
    size_t response_size{};
    unsigned result_rcode{};
    uint8_t* poison_on_stop{};

    Submission start(Attempt key, Transport transport, const Server& server, View bytes) {
        ++starts;
        offered = key;
        if (submission != Submission::accepted)
            return submission;
        assert(count < 128 && bytes.size <= sizeof(sent[0].bytes));
        for (unsigned i = 0; i < count; ++i)
            assert(!(sent[i].key == key));
        auto& s = sent[count++];
        s.key = key;
        s.transport = transport;
        s.server = server;
        s.size = bytes.size;
        s.live = true;
        memcpy(s.bytes, bytes.data, bytes.size);
        return Submission::accepted;
    }

    void stop(Attempt key) {
        for (unsigned i = 0; i < count; ++i)
            if (sent[i].key == key) {
                assert(sent[i].live);
                sent[i].live = false;
                ++stops;
                if (poison_on_stop) {
                    *poison_on_stop = 0;
                    poison_on_stop = nullptr;
                }
                return;
            }
        assert(false);
    }

    Acceptance classify(const Response&) {
        return decision;
    }

    void complete(uint64_t request, Resolution result, const Response* reply) {
        assert(!completions++);
        completed_request = request;
        resolution = result;
        assert((result == Resolution::answer) == bool(reply));
        if (reply) {
            assert(read16(reply->packet.data) == read16(last().bytes)); // Before RX retirement.
            result_rcode = reply->rcode;
        }
    }

    Sent& last() {
        assert(count);
        return sent[count - 1];
    }

    View answer(unsigned rcode = 0, bool tc = false) {
        const auto& s = last();
        response_size = s.size;
        memcpy(response, s.bytes, s.size);
        response[2] = tc ? 0x83 : 0x81;
        response[3] = uint8_t(0x80 | rcode);
        return {response, response_size};
    }

    View bare_formerr() {
        memset(response, 0, 12);
        response_size = 12;
        response[0] = last().bytes[0];
        response[1] = last().bytes[1];
        response[2] = 0x80;
        response[3] = 1;
        return {response, 12};
    }

    Input deliver(Transaction& tx, uint64_t now, unsigned rcode = 0, bool tc = false) {
        const auto key = last().key;
        const auto transport = last().transport;
        const auto server = last().server;
        return tx.receive(key, transport, server, answer(rcode, tc), now, *this);
    }
};

Name name() {
    Name n;
    assert(Name::parse("www.example", 11, n));
    return n;
}

RetryPolicy policy() {
    RetryPolicy p;
    p.timeout_ns = 1000;
    p.retry_ns = 100;
    p.retry_cap_ns = 400;
    p.backpressure_ns = 10;
    p.rounds = 2;
    return p;
}

const Server servers[]{{0xc0000201, 53, 2, 1}, {0xc0000202, 53, 3, 9}};

void admission_and_cancellation() {
    Transaction tx;
    Io io;
    Random random;
    auto p = policy();
    p.rounds = 0;
    assert(!tx.begin(1, name(), Type::a, servers, 2, p, 100));
    p = policy();
    Server duplicate[]{servers[0], servers[0]};
    assert(!tx.begin(1, name(), Type::a, duplicate, 2, p, 100));
    assert(!tx.begin(0, name(), Type::a, servers, 2, p, 100));
    assert(!tx.begin(1, name(), Type::a, servers, 2, p, 100, 100));
    assert(!tx.cancel(io));
    assert(tx.begin(1, name(), Type::a, servers, 2, p, 100) && tx.next_deadline() == 0);
    assert(!tx.begin(2, name(), Type::a, servers, 2, p, 100));
    tx.drive(100, io, random);
    assert(io.count == 1 && io.last().server == servers[0]);
    assert(tx.cancel(io) && tx.done() && io.completions == 1 && io.stops == 1);
    assert(io.resolution == Resolution::cancelled && !tx.cancel(io));
    tx.drive(10000, io, random);
    assert(io.count == 1 && io.completions == 1);
    assert(io.deliver(tx, 101) == Input::ignored);
}

void identity_and_success() {
    Transaction tx;
    Io io;
    Random random;
    assert(tx.begin(9, name(), Type::a, servers, 2, policy(), 100));
    tx.drive(100, io, random);
    auto s = io.last();
    auto packet = io.answer();
    Server foreign = s.server;
    ++foreign.port;
    assert(tx.receive(s.key, s.transport, foreign, packet, 101, io) == Input::ignored);
    foreign = s.server;
    ++foreign.generation;
    assert(tx.receive(s.key, s.transport, foreign, packet, 101, io) == Input::ignored);
    Attempt old = s.key;
    ++old.serial;
    assert(tx.receive(old, s.transport, s.server, packet, 101, io) == Input::ignored);
    assert(tx.receive(s.key, Transport::tcp, s.server, packet, 101, io) == Input::ignored);
    io.response[0] ^= 1;
    assert(tx.receive(s.key, s.transport, s.server, packet, 101, io) == Input::ignored);
    packet = io.answer();
    io.response[13] = 'x';
    assert(tx.receive(s.key, s.transport, s.server, packet, 101, io) == Input::ignored);
    packet = io.answer();
    assert(tx.receive(s.key, s.transport, s.server, {packet.data, 3}, 101, io) == Input::malformed);
    assert(!io.stops && !io.completions);
    io.poison_on_stop = io.response;
    assert(tx.receive(s.key, s.transport, s.server, packet, 101, io) == Input::completed);
    assert(tx.done() && io.resolution == Resolution::answer && io.completed_request == 9 &&
           io.stops == 1);
    assert(tx.next_deadline() == UINT64_MAX && io.response[0] == 0);
}

void failover_and_retry() {
    Transaction tx;
    Io io;
    Random random;
    auto p = policy();
    assert(tx.begin(2, name(), Type::aaaa, servers, 2, p, 100));
    p.rounds = 0; // The admitted snapshot is independent of later caller edits.
    tx.drive(100, io, random);
    assert(io.deliver(tx, 101, 5) == Input::advanced && io.stops == 1);
    tx.drive(101, io, random);
    assert(io.count == 2 && io.last().server == servers[1]);
    assert(io.deliver(tx, 102, 3) == Input::completed && io.result_rcode == 3);

    Transaction timeout;
    Io lost;
    Random rng;
    assert(timeout.begin(3, name(), Type::a, servers, 2, policy(), 100));
    uint64_t now = 100;
    unsigned turns = 0;
    while (!timeout.done()) {
        assert(++turns < 30);
        timeout.drive(now, lost, rng);
        const auto next = timeout.next_deadline();
        if (next && next != UINT64_MAX)
            now = next;
    }
    assert(lost.count == 4 && lost.stops == 4 && lost.completions == 1);
    assert(lost.sent[0].server == servers[0] && lost.sent[1].server == servers[1]);
    assert(lost.sent[2].server == servers[0] && lost.sent[3].server == servers[1]);
    assert(lost.resolution == Resolution::timeout);

    Transaction failures;
    Io bad;
    Random entropy;
    bad.submission = Submission::failed;
    assert(failures.begin(4, name(), Type::ptr, servers, 2, policy(), 100));
    for (unsigned i = 0; i < 4; ++i)
        failures.drive(100, bad, entropy);
    assert(failures.done() && bad.resolution == Resolution::server_failure && !bad.stops);
}

void edns_and_tcp() {
    Transaction tx;
    Io io;
    Random random;
    assert(tx.begin(5, name(), Type::a, servers, 2, policy(), 100));
    tx.drive(100, io, random);
    auto first = io.last();
    assert(read16(first.bytes + 10) == 1);
    auto bare = io.bare_formerr();
    assert(tx.receive(first.key, Transport::udp, first.server, bare, 101, io) == Input::advanced);
    tx.drive(101, io, random);
    assert(read16(io.last().bytes + 10) == 0 && io.count == 2);
    assert(io.last().key.serial != first.key.serial);
    assert(io.deliver(tx, 102, 0, true) == Input::advanced);
    auto udp = io.last();
    tx.drive(102, io, random);
    assert(io.last().transport == Transport::tcp && read16(io.last().bytes + 10) == 0);
    assert(tx.receive(udp.key, Transport::udp, udp.server, io.answer(), 102, io) == Input::ignored);
    assert(io.deliver(tx, 103, 0, true) == Input::advanced); // TC on TCP cannot loop.
    tx.drive(103, io, random);
    assert(io.last().transport == Transport::udp && io.last().server == servers[1]);
    assert(read16(io.last().bytes + 10) == 1); // EDNS downgrade is per upstream.
    assert(io.deliver(tx, 104) == Input::completed && io.stops == 4);

    Transaction tcp;
    Io tcp_io;
    Random r;
    assert(tcp.begin(6, name(), Type::a, servers, 1, policy(), 100));
    tcp.drive(100, tcp_io, r);
    assert(tcp_io.deliver(tcp, 101, 0, true) == Input::advanced);
    tcp.drive(101, tcp_io, r);
    assert(tcp_io.last().transport == Transport::tcp &&
           tcp_io.deliver(tcp, 102) == Input::completed);
}

void edns_error_variants() {
    for (unsigned variant = 0; variant < 3; ++variant) {
        Transaction tx;
        Io io;
        Random random;
        assert(tx.begin(12 + variant, name(), Type::a, servers, 2, policy(), 100));
        tx.drive(100, io, random);
        auto packet = io.answer();
        if (variant == 0)
            io.response[io.response_size - 6] = 1; // Extended BADVERS=16.
        else if (variant == 1)
            io.response[io.response_size - 5] = 1; // EDNS version.
        else
            io.response[3] = 0x81; // Matched-question FORMERR.
        assert(tx.receive(io.last().key, Transport::udp, io.last().server, packet, 101, io) ==
               Input::advanced);
        tx.drive(101, io, random);
        assert(read16(io.last().bytes + 10) == 0);
        const auto bare = io.bare_formerr();
        assert(tx.receive(io.last().key, Transport::udp, io.last().server, bare, 102, io) ==
               Input::advanced);
        tx.drive(102, io, random);
        assert(io.last().server == servers[1]);
        assert(io.deliver(tx, 103) == Input::completed);
    }
    // Zero is a valid DNS wire ID; stale transport identities still cannot win.
    Transaction collision;
    Io io;
    auto zero = [] { return uint32_t(0); };
    assert(collision.begin(20, name(), Type::a, servers, 1, policy(), 100));
    collision.drive(100, io, zero);
    const auto old = io.last();
    assert(read16(old.bytes) == 0 && io.deliver(collision, 101, 0, true) == Input::advanced);
    collision.drive(101, io, zero);
    assert(read16(io.last().bytes) == 0);
    assert(collision.receive(old.key, old.transport, old.server, io.answer(), 102, io) ==
           Input::ignored);
    assert(io.deliver(collision, 102) == Input::completed);
}

void wide_upstreams() {
    Server upstreams[12];
    for (unsigned i = 0; i < 12; ++i)
        upstreams[i] = {0xc0000201 + i, 53, 0, 0};
    Transaction tx;
    Io io;
    Random random;
    assert(tx.begin(22, name(), Type::a, upstreams, 12, policy(), 100));
    uint64_t now = 100;
    for (unsigned i = 0; i < 11; ++i) {
        tx.drive(now, io, random);
        assert(io.last().server == upstreams[i] && read16(io.last().bytes + 10) == 1);
        if (i == 10) {
            const auto bare = io.bare_formerr();
            assert(tx.receive(io.last().key, Transport::udp, upstreams[i], bare, ++now, io) ==
                   Input::advanced);
            tx.drive(now, io, random);
            assert(io.last().server == upstreams[i] && read16(io.last().bytes + 10) == 0);
        }
        assert(io.deliver(tx, ++now, 5) == Input::advanced);
    }
    tx.drive(now, io, random);
    assert(io.last().server == upstreams[11] && read16(io.last().bytes + 10) == 1);
    assert(io.deliver(tx, ++now) == Input::completed && io.stops == 13);
}

void semantic_feedback() {
    Transaction tx;
    Io io;
    Random random;
    assert(tx.begin(21, name(), Type::a, servers, 2, policy(), 100));
    tx.drive(100, io, random);
    io.decision = Acceptance::next_server;
    assert(io.deliver(tx, 101) == Input::advanced && io.stops == 1 && !io.completions);
    tx.drive(101, io, random);
    assert(io.last().server == servers[1]);
    io.decision = Acceptance::capacity;
    assert(io.deliver(tx, 102) == Input::completed && io.resolution == Resolution::capacity);
    assert(io.stops == 2 && io.completions == 1);
}

void pressure_and_deadlines() {
    Transaction tx;
    Io io;
    Random random;
    io.submission = Submission::blocked;
    assert(tx.begin(7, name(), Type::a, servers, 1, policy(), 100));
    tx.drive(100, io, random);
    const auto offered = io.offered;
    assert(io.starts == 1 && !io.count && random.calls == 2 && tx.next_deadline() == 110);
    tx.drive(105, io, random);
    assert(io.starts == 1 && random.calls == 2);
    tx.writable(offered);
    io.submission = Submission::accepted;
    tx.drive(105, io, random);
    assert(io.count == 1 && io.last().key == offered && random.calls == 2);
    assert(tx.failed(offered, 106, io));
    tx.drive(106, io, random);
    assert(io.count == 2 && !(io.last().key == offered));
    assert(!tx.failed(offered, 107, io));
    assert(tx.cancel(io, true) && io.resolution == Resolution::stopped && io.stops == 2);

    Transaction pending;
    Io full;
    Random rng;
    full.submission = Submission::blocked;
    assert(pending.begin(8, name(), Type::a, servers, 1, policy(), 100, 105));
    pending.drive(100, full, rng);
    assert(pending.next_deadline() == 105);
    pending.drive(105, full, rng);
    assert(full.resolution == Resolution::timeout && !full.stops);

    Transaction late;
    Io delayed;
    Random rnd;
    assert(late.begin(10, name(), Type::a, servers, 1, policy(), 100, 105));
    late.drive(100, delayed, rnd);
    assert(delayed.deliver(late, 105) == Input::completed &&
           delayed.resolution == Resolution::timeout);
    assert(delayed.stops == 1 && delayed.completions == 1);

    Transaction overflow;
    Io edge;
    Random seed;
    assert(!overflow.begin(11, name(), Type::a, servers, 1, policy(), UINT64_MAX - 1));
    assert(overflow.begin(11, name(), Type::a, servers, 1, policy(), UINT64_MAX - 5));
    overflow.drive(UINT64_MAX - 5, edge, seed);
    assert(overflow.next_deadline() == UINT64_MAX - 1);
    overflow.drive(UINT64_MAX - 1, edge, seed);
    assert(edge.resolution == Resolution::timeout);
}
}

extern "C" int tunix_network_dns_transaction_test() {
    admission_and_cancellation();
    identity_and_success();
    failover_and_retry();
    edns_and_tcp();
    edns_error_variants();
    wide_upstreams();
    semantic_feedback();
    pressure_and_deadlines();
    puts(
        "network DNS transactions: identity, retries, EDNS, TCP fallback, pressure and cancellation passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dns_transaction_test();
}
#endif

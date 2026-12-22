// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/tcp/server.hpp"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <vector>
#include <memory>
#include <type_traits>

namespace {
using namespace network;
using namespace network::tcp;

struct Transport {
    std::vector<Header> packets;

    bool local(uint32_t ip) {
        return ip >> 24 == 127;
    }

    bool select(uint32_t ip, uint32_t bound, uint32_t& source, unsigned& route) {
        if (!local(ip) || (bound && !local(bound)))
            return false;
        source = bound ? bound : 0x7f000001;
        route = 0;
        return true;
    }

    uint32_t random() {
        return 100;
    }

    bool emit(uint32_t, uint32_t, Header h, Options, internet::Bytes) {
        packets.push_back(h);
        return true;
    }

    [[noreturn]] void fatal() {
        abort();
    }
};

uint64_t serial = 1;

socket::Message request(socket::Operation operation, uint64_t endpoint = 0, uint64_t cookie = 7) {
    socket::Message m;
    m.request = {socket::version, operation, 0, serial++, endpoint, 42, cookie, 0, 0, {}};
    return m;
}
}

template <bool Pooled = false, bool Manual = false>
void scenario(bool distributed, unsigned abandon = 0) {
    Directory<> directory(1);
    socket::Tokens tokens;
    Transport transport;
    ReceiveBudget budget(40 * sizeof(ReceiveChunk));
    ReceivePool first_pool(budget), second_pool(budget);
    using Receiver = std::conditional_t<Pooled, ReceiveBuffer<(1u << 30), PooledReceiveStorage<>>,
                                        ReceiveBuffer<65536>>;
    using Streams = Server<Transport, Receiver>;
    auto server =
        std::make_unique<Streams>(1, directory, transport, tokens, Pooled ? &first_pool : nullptr);
    auto peer =
        std::make_unique<Streams>(0, directory, transport, tokens, Pooled ? &second_pool : nullptr);
    auto* flow = distributed ? peer.get() : server.get();
    flow->receive_window(65535);
    using Op = socket::Operation;
    auto create = request(Op::create);
    create.request.argument[0] = 1;
    server->request(create, 0);
    assert(create.reply.outcome == socket::Outcome::offered && !create.reply.error);
    const auto id = create.reply.result;
    assert(id % 2 == 1);
    auto commit = request(Op::acknowledge, id);
    commit.request.argument[0] = create.reply.request;
    commit.request.argument[1] = create.reply.token;
    server->request(commit, 0);
    assert(!commit.reply.error);
    // A copied broker grant is valid only for the matching address port.
    // Neither a malformed stamp nor absent authority may consume the socket.
    socket::Address low{};
    write16(low.port, 22);
    for (auto grant : {0u, 23u, 1024u}) {
        auto denied = request(Op::bind, id);
        denied.uid = 1001;
        denied.request.argument[1] = grant;
        denied.request.payload_bytes = sizeof(low);
        memcpy(denied.data, &low, sizeof(low));
        server->request(denied, 0);
        assert(denied.reply.error == (grant ? EINVAL : EACCES));
    }
    auto bind = request(Op::bind, id);
    socket::Address a{};
    if (abandon == 5)
        write32(a.address, 0x7f000001);
    write16(a.port, 12345);
    memcpy(bind.data, &a, sizeof(a));
    bind.request.payload_bytes = sizeof(a);
    server->request(bind, 0);
    assert(!bind.reply.error);
    if constexpr (Manual) {
        assert(server->receive_policy({65535, default_receive_ceiling}));
        auto set = request(Op::set_option, id);
        set.request.argument[0] = 2;
        set.request.payload_bytes = 8;
        uint64_t value = 0;
        memcpy(set.data, &value, 8);
        server->request(set, 0);
        assert(set.reply.error == EINVAL);
        set = request(Op::set_option, id);
        set.request.argument[0] = 2;
        set.request.payload_bytes = 8;
        value = 1;
        memcpy(set.data, &value, 8);
        server->request(set, 0);
        assert(!set.reply.error);
        auto get = request(Op::get_option, id);
        get.request.argument[0] = 2;
        server->request(get, 0);
        memcpy(&value, get.data, 8);
        assert(!get.reply.error && value == 256); // Minimum includes scale quantum.
        set = request(Op::set_option, id);
        set.request.argument[0] = 2;
        set.request.payload_bytes = 8;
        value = 17u << 20;
        memcpy(set.data, &value, 8);
        server->request(set, 0);
        assert(!set.reply.error);
    }
    auto listen = request(Op::listen, id);
    listen.request.argument[0] = 2;
    server->request(listen, 0);
    assert(!listen.reply.error && server->placement_load() == 0);
    Tuple tuple{0x7f000001, 0x7f000002, 12345, 2000};
    Binding found;
    assert(directory.lookup(tuple, found) && found.endpoint == id && found.owner == 1);
    Segment syn_packet;
    syn_packet.header = {2000, 12345, 200, 0, 32768, 0, syn};
    if constexpr (Pooled) {
        auto& pool = distributed ? second_pool : first_pool;
        assert(flow->receive_policy({65535, default_receive_ceiling}));
        // No SYN credit without funding. The requested refill goes only to this
        // owner's cache; a duplicate SYN can retry once it has arrived.
        flow->input(id, tuple, syn_packet, 1);
        assert(transport.packets.empty());
        pool.service();
        pool.collect();
    }
    flow->input(id, tuple, syn_packet, 1);
    assert(transport.packets.size() == 1 && transport.packets[0].flags == (syn | ack));
    assert(flow->configuration_allowed([](uint32_t) { return true; }));
    assert(!flow->configuration_allowed([](uint32_t) { return false; }));
    if (abandon == 6) {
        auto syn_for = [&](const Tuple& target) {
            syn_packet.header.source = target.peer_port;
            flow->input(id, target, syn_packet, 1);
        };
        auto ack_for = [&](const Tuple& target, uint64_t now) {
            Segment final_ack;
            final_ack.header = {target.peer_port, target.local_port, 201, 101, 32768, 0, ack};
            flow->input(id, target, final_ack, now);
        };
        auto second = tuple;
        auto third = tuple;
        ++second.peer_port;
        third.peer_port += 2;
        syn_for(second);
        ack_for(tuple, 2);
        syn_for(third); // A completed child no longer occupies a SYN slot.
        ack_for(second, 2);
        ack_for(third, 2);
        assert(directory.lookup(third, found) && found.endpoint == id);
        auto accept = request(Op::accept, id);
        accept.request.argument[0] = 88;
        server->request(accept, 3);
        assert(!accept.reply.error && accept.reply.outcome == socket::Outcome::offered);
        commit = request(Op::acknowledge, id);
        commit.request.argument[0] = accept.reply.request;
        commit.request.argument[1] = accept.reply.token;
        server->request(commit, 3);
        assert(!commit.reply.error);
        ack_for(third, 4); // Promotion uses the original ISS/options/cache entry.
        assert(directory.lookup(third, found) && found.endpoint != id);
        return;
    }
    auto close_unaccepted = [&] {
        auto close = request(Op::release, id);
        server->request(close, 2);
        assert(!close.reply.error && !server->contains(id));
        flow->tick(3, [](socket::Message&) {});
        assert(!directory.lookup(tuple, found));
        assert(flow->next_deadline() == UINT64_MAX);
    };
    if (abandon == 3) {
        flow->clear(); // Includes half-open reservations owned for remote listeners.
        if constexpr (Pooled)
            assert(!(distributed ? second_pool : first_pool).borrowed());
        return;
    }
    if (abandon == 1) {
        close_unaccepted();
        return;
    }
    flow->receive_window(32768); // Cached handshake retains its original credit.
    Segment final;
    final.header = {2000, 12345, 201, 101, 32768, 0, ack};
    uint8_t bytes[]{1, 2, 3};
    final.payload = {bytes, 3};
    flow->input(id, tuple, final, 2);
    assert(directory.lookup(tuple, found) && found.endpoint != id &&
           found.owner == unsigned(distributed ? 0 : 1));
    const auto child = found.endpoint;
    if (abandon == 2) {
        close_unaccepted();
        assert(!flow->contains(child));
        return;
    }
    const auto prior = transport.packets.size();
    flow->input(id, tuple, final, 2); // Already queued listener hint after expansion.
    for (size_t i = prior; i < transport.packets.size(); ++i)
        assert(!(transport.packets[i].flags & rst));

    unsigned notifications = 0;
    server->tick(3, [&](socket::Message& m) {
        assert(m.state_endpoint == id && (m.readiness & POLLIN));
        ++notifications;
    });
    assert(notifications == 1);
    auto accept = request(Op::accept, id);
    accept.request.argument[0] = 88;
    server->request(accept, 4);
    assert(!accept.reply.error && accept.reply.outcome == socket::Outcome::offered &&
           accept.reply.result == child);
    auto cancel = request(Op::cancel, id);
    cancel.request.argument[0] = accept.reply.request;
    cancel.request.argument[1] = accept.reply.token;
    if (abandon >= 4) {
        auto absent = [](uint32_t) { return false; };
        auto publish = [](socket::Message&) {};
        server->withdraw(absent, publish);
        if (flow != server.get())
            flow->withdraw(absent, publish);
        server->request(cancel, 5);
        assert(!cancel.reply.error && !(cancel.readiness & POLLIN));
        flow->tick(6, publish);
        assert(!flow->contains(child));
        auto next = request(Op::accept, id);
        next.request.argument[0] = 99;
        server->request(next, 7);
        assert(next.reply.error == (abandon == 5 ? EADDRNOTAVAIL : EAGAIN));
        return;
    }
    server->request(cancel, 5);
    assert(!cancel.reply.error && (cancel.readiness & POLLIN));
    accept = request(Op::accept, id);
    accept.request.argument[0] = 88;
    server->request(accept, 6);
    assert(accept.reply.result == child);
    commit = request(Op::acknowledge, id);
    commit.request.argument[0] = accept.reply.request;
    commit.request.argument[1] = accept.reply.token;
    server->request(commit, 7);
    assert(!commit.reply.error && !(commit.readiness & POLLIN));
    // Commit must survive listener withdrawal even before the remote owner has
    // adopted the child cookie. The next request performs that adoption.
    auto release = request(Op::release, id);
    server->request(release, 7);
    assert(!release.reply.error && !server->contains(id));
    auto receive = request(Op::receive, child, 88);
    receive.request.argument[0] = 3;
    flow->request(receive, 8);
    assert(!receive.reply.error && receive.reply.result == 3 &&
           !memcmp(receive.data + sizeof(socket::Datagram), bytes, 3));
    auto competing = request(Op::receive, child, 88);
    competing.request.argument[0] = 1;
    flow->request(competing, 8);
    assert(competing.reply.error == EAGAIN &&
           competing.reply.outcome == socket::Outcome::rejected_no_effect);
    auto during_read = request(Op::send, child, 88);
    during_read.data[0] = 'x';
    during_read.request.payload_bytes = 1;
    flow->request(during_read, 8);
    assert(!during_read.reply.error && during_read.reply.result == 1);
    auto control_busy = request(Op::local_name, child, 88);
    flow->request(control_busy, 8);
    assert(control_busy.reply.error == EBUSY &&
           control_busy.reply.outcome == socket::Outcome::rejected_no_effect);
    auto invalid_cookie = request(Op::send, child, 89);
    flow->request(invalid_cookie, 8);
    assert(invalid_cookie.reply.error == EBADF);
    cancel = request(Op::cancel, child, 88);
    cancel.request.argument[0] = receive.reply.request;
    cancel.request.argument[1] = receive.reply.token;
    flow->request(cancel, 9);
    assert(!cancel.reply.error);
    receive = request(Op::receive, child, 88);
    receive.request.argument[0] = 3;
    flow->request(receive, 10);
    assert(receive.reply.result == 3);
    commit = request(Op::acknowledge, child, 88);
    commit.request.argument[0] = receive.reply.request;
    commit.request.argument[1] = receive.reply.token;
    flow->request(commit, 11);
    assert(!commit.reply.error && !(commit.readiness & POLLIN));
    assert(directory.lookup(tuple, found) && found.endpoint == child); // Accepted child survives.
    flow->receive_window(32768); // Existing peer credit must not shrink.
    auto rcv = request(Op::get_option, child, 88);
    rcv.request.argument[0] = 2;
    flow->request(rcv, 12);
    uint64_t size = 0;
    memcpy(&size, rcv.data, sizeof(size));
    assert(!rcv.reply.error && rcv.reply.payload_bytes == 8 &&
           size == (Manual ? (17u << 20) : 65535u));
    auto snd = request(Op::get_option, child, 88);
    snd.request.argument[0] = 3;
    flow->request(snd, 12);
    memcpy(&size, snd.data, sizeof(size));
    assert(!snd.reply.error && snd.reply.payload_bytes == 8 && size == 32768);
    server->clear();
    peer->clear();
    assert(!directory.lookup(tuple, found));
}

void cold_connect() {
    Directory<> directory(1);
    socket::Tokens tokens;
    Transport transport;
    ReceiveBudget budget(5 * sizeof(ReceiveChunk));
    ReceivePool pool(budget);
    using Receiver = ReceiveBuffer<(1u << 30), PooledReceiveStorage<>>;
    auto server =
        std::make_unique<Server<Transport, Receiver>>(0, directory, transport, tokens, &pool);
    using Op = socket::Operation;
    auto create = request(Op::create);
    create.request.argument[0] = 1;
    server->request(create, 0);
    const auto id = create.reply.result;
    auto commit = request(Op::acknowledge, id);
    commit.request.argument[0] = create.reply.request;
    commit.request.argument[1] = create.reply.token;
    server->request(commit, 0);
    // A tiny explicit buffer on a large-ceiling installation still admits
    // the handshake and advertises its actual unscaled initial credit.
    assert(server->receive_policy({65535, default_receive_ceiling}));
    auto set = request(Op::set_option, id);
    set.request.argument[0] = 2;
    uint64_t tiny = 1;
    set.request.payload_bytes = sizeof(tiny);
    memcpy(set.data, &tiny, sizeof(tiny));
    server->request(set, 0);
    assert(!set.reply.error);
    socket::Address address{};
    write32(address.address, 0x7f000002);
    write16(address.port, 9000);
    auto connect = request(Op::connect, id);
    connect.request.payload_bytes = sizeof(address);
    memcpy(connect.data, &address, sizeof(address));
    server->request(connect, 1);
    assert(connect.reply.error == ENOBUFS && transport.packets.empty());
    auto name = request(Op::local_name, id);
    server->request(name, 1);
    socket::Address unbound{};
    memcpy(&unbound, name.data, sizeof(unbound));
    assert(!name.reply.error && !read16(unbound.port)); // Failure did not bind a port.
    pool.service();
    pool.collect();
    connect = request(Op::connect, id);
    connect.request.payload_bytes = sizeof(address);
    memcpy(connect.data, &address, sizeof(address));
    server->request(connect, 2);
    assert(connect.reply.error == EINPROGRESS && transport.packets.size() == 1);
    assert(transport.packets.front().window == 256);
    assert(server->placement_load() == 1);
    auto release = request(Op::release, id);
    server->request(release, 3);
    assert(!release.reply.error && server->placement_load() == 0);
    server->clear();
    assert(!pool.borrowed() && server->placement_load() == 0);
}

static void shared_receive_window() {
    struct Stream {
        unsigned offset{};

        unsigned readable() const {
            return 32 - offset;
        }

        unsigned copy(uint8_t* out, unsigned n, unsigned skip = 0) {
            for (unsigned i = 0; i < n; ++i)
                out[i] = offset + skip + i;
            return n;
        }

        bool consume(unsigned n) {
            assert(n <= readable());
            offset += n;
            return true;
        }
    } stream;

    alignas(4096) uint8_t data[8192]{};
    receive::Cursor cursor{receive::closed};
    receive::Attachment mapping{17, uintptr_t(&cursor), uintptr_t(data), 2, 0};
    ReadWindow window;
    assert(window.attach(mapping) && !window.attach(mapping));
    window.refresh(stream);
    auto& header = *reinterpret_cast<receive::Header*>(data);
    const auto first = cursor.position;
    assert(header.tail == first + 31 && receive::payload(&header)[30] == 30);
    cursor.position += 7;
    window.refresh(stream);
    assert(stream.offset == 7 && header.start == first);
    cursor.position |= receive::busy;
    assert(!window.withdraw(stream, 12) && header.withdrawing);
    cursor.position = first + 11;
    assert(window.withdraw(stream, 13) && stream.offset == 11 &&
           cursor.position == receive::closed);
    window.refresh(stream);
    assert(cursor.position > first + 31 && receive::payload(&header)[0] == 11);
    cursor.position |= receive::busy;
    assert(!window.withdraw(stream, 20));
    assert(window.withdraw(stream, window.deadline()) && stream.offset == 11);
    window.refresh(stream);
    assert(cursor.position == receive::closed);
    window.detach(stream, 100);
    assert(window.attach(mapping));
    window.refresh(stream);
    cursor.position = header.tail;
    window.refresh(stream);
    assert(cursor.position == receive::closed && stream.readable() == 1);
    window.detach(stream, 110);
}

void grow_live_endpoints() {
    Directory<> directory(1);
    socket::Tokens tokens;
    Transport transport;
    Server<Transport> server(0, directory, transport, tokens);
    using Op = socket::Operation;

    uint64_t ids[257];
    for (unsigned i = 0; i < 257; ++i) {
        auto create = request(Op::create, 0, i + 1);
        create.request.argument[0] = 1;
        server.request(create, 0);
        assert(create.reply.outcome == socket::Outcome::offered && !create.reply.error);
        ids[i] = create.reply.result;
        auto commit = request(Op::acknowledge, ids[i], i + 1);
        commit.request.argument[0] = create.reply.request;
        commit.request.argument[1] = create.reply.token;
        server.request(commit, 0);
        assert(!commit.reply.error);
    }
    for (unsigned i = 0; i < 257; i += 2) {
        auto close = request(Op::release, ids[i], i + 1);
        server.request(close, 0);
        assert(!close.reply.error && !server.contains(ids[i]));
    }
    for (unsigned i = 1; i < 257; i += 2)
        assert(server.contains(ids[i]));
    server.clear();
    for (auto id : ids)
        assert(!server.contains(id));
}

int main() {
    grow_live_endpoints();
    shared_receive_window();
    cold_connect();
    scenario(false);
    scenario(true);
    scenario<true>(false);
    scenario<true>(true);
    scenario<true, true>(false);
    scenario<true, true>(true);
    for (unsigned phase = 1; phase <= 3; ++phase) {
        scenario(false, phase);
        scenario(true, phase);
        scenario<true>(false, phase);
        scenario<true>(true, phase);
    }
    for (unsigned phase = 4; phase <= 6; ++phase) {
        scenario(false, phase);
        scenario(true, phase);
    }
    puts(
        "network TCP server: local/distributed listener, transactional accept/read and owner identity passed");
}

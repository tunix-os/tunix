// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "userspace/services/network/resolver/socket_transport.hpp"
#include "userspace/services/network/udp/server.hpp"
#include "userspace/services/network/tcp/server.hpp"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

namespace dns_test {
using namespace network;
using namespace network::resolver;
using Pool = runtime::PacketPool<16, 8192>;

/** Real native socket engines with an explicitly clocked packet boundary. No host
 * sockets, kernel descriptors, background threads or foreign protocol shims. */
struct Fixture {
    socket::Tokens tokens;
    udp::Bindings<> bindings{1};
    tcp::Directory<> directory{1};
    Pool pool{1};
    udp::Server<Pool, Fixture> datagrams{0, bindings, *this, tokens};
    tcp::Server<Fixture> streams{0, directory, *this, tokens};
    SocketTransport<Fixture> io{*this, 2};
    bool room = true, admitted = true;
    uint32_t entropy = 4321;
    uint64_t udp_id{}, tcp_id{}, last_cookie{};
    unsigned sends{}, releases{}, requests{}, rng_calls{}, atomic_sends{}, admissions{};
    uint32_t last_admission{};
    void* observer{};
    bool (*observe_state)(void*, const socket::Message&){};

    bool notify(const socket::Message& state) {
        return observe_state ? observe_state(observer, state) : io.observe(state);
    }

    uint16_t local_port{};
    tcp::Header emitted;

    struct Sent {
        uint64_t endpoint{};
        uint16_t port{};
        size_t size{};
        uint8_t bytes[512]{};
    } sent[64];

    uint8_t output[4096];
    size_t output_size{};
    uint32_t acknowledged{};
    uint32_t peer_sequence = 701;

    ~Fixture() {
        io.stop_all(1000000000);
    }

    [[noreturn]] void fatal() {
        abort();
    }

    uint64_t endpoint() {
        return tokens.endpoint(0);
    }

    uint64_t token() {
        return tokens.take();
    }

    uint32_t random() {
        ++rng_calls;
        return entropy++;
    }

    bool local(uint32_t ip) {
        return ip == 0x7f000001;
    }

    bool writable(bool needs_id) {
        // DNS must still be writable when the physical IPv4 ID lane is full.
        return room && !needs_id;
    }

    bool select(uint32_t peer, uint32_t bound, uint32_t& source, unsigned& route) {
        if (peer != 0x7f000002 || (bound && !local(bound)))
            return false;
        source = 0x7f000001;
        route = 0;
        return true;
    }

    bool admit(const resolver::Server& server, uint32_t& source) {
        ++admissions;
        last_admission = server.address;
        if (!admitted || server.link != 2 || server.generation != 3)
            return false;
        unsigned route;
        return select(server.address, 0, source, route);
    }

    int send(unsigned, uint32_t, uint32_t, uint16_t source, uint16_t destination,
             internet::Bytes bytes) {
        if (!room)
            return EAGAIN;
        assert(destination == 53 && bytes.size <= sizeof(output));
        local_port = source;
        memcpy(output, bytes.data, bytes.size);
        output_size = bytes.size;
        if (sends < 64 && bytes.size <= 512) {
            udp::Binding binding;
            assert(bindings.lookup(1, 0x7f000001, source, 0x7f000002, destination, binding));
            auto& record = sent[sends];
            record.endpoint = binding.endpoint;
            record.port = source;
            record.size = bytes.size;
            memcpy(record.bytes, bytes.data, bytes.size);
        }
        ++sends;
        return 0;
    }

    int send_atomic(unsigned route, uint32_t source, uint32_t dest, uint16_t port,
                    uint16_t peer_port, internet::Bytes bytes) {
        ++atomic_sends;
        return send(route, source, dest, port, peer_port, bytes);
    }

    bool emit(uint32_t, uint32_t, tcp::Header h, tcp::Options, internet::Bytes bytes) {
        if (!room)
            return false;
        emitted = h;
        local_port = h.source;
        if (bytes.size) {
            assert(bytes.size <= sizeof(output));
            memcpy(output, bytes.data, bytes.size);
            output_size = bytes.size;
            acknowledged = h.sequence + bytes.size;
            ++sends;
        }
        return true;
    }

    void request(Transport transport, socket::Message& m, uint64_t now) {
        ++requests;
        if (m.request.operation == socket::Operation::release)
            ++releases;
        if (transport == Transport::udp)
            datagrams.request(m, true);
        else
            streams.request(m, now, true);
        if (m.request.operation == socket::Operation::create && !m.reply.error) {
            (transport == Transport::udp ? udp_id : tcp_id) = m.reply.result;
            last_cookie = m.request.cookie;
        }
    }

    void udp_input(internet::Bytes bytes, uint32_t source = 0x7f000002, uint16_t port = 53,
                   uint64_t endpoint = 0, uint16_t local = 0) {
        udp::Delivery<Pool> delivery;
        delivery.endpoint = endpoint ? endpoint : udp_id;
        delivery.domain = 1;
        delivery.source = source;
        delivery.source_port = port;
        delivery.destination = 0x7f000001;
        delivery.destination_port = local ? local : local_port;
        delivery.payload = pool.create(bytes.data, bytes.size);
        assert(delivery.payload);
        socket::Message state;
        datagrams.input(delivery, state);
        if (state.state_sequence)
            assert(notify(state));
        delivery.payload.reset();
    }

    void tcp_input(internet::Bytes bytes, uint64_t now, bool end = false) {
        tcp::Segment segment;
        segment.header = {53,
                          local_port,
                          peer_sequence,
                          acknowledged,
                          65535,
                          0,
                          uint8_t(tcp::ack | (end ? tcp::fin : 0))};
        segment.payload = bytes;
        streams.input(tcp_id, {0x7f000001, 0x7f000002, local_port, 53}, segment, now);
        peer_sequence += bytes.size + (end ? 1 : 0);
        streams.tick(now, [&](socket::Message& m) { assert(notify(m)); });
    }

    void handshake(uint64_t now) {
        const auto iss = emitted.sequence;
        assert(emitted.flags & tcp::syn);
        tcp::Segment reply;
        reply.header = {53, local_port, 700, iss + 1, 65535, 0, tcp::syn | tcp::ack};
        acknowledged = iss + 1;
        streams.input(tcp_id, {0x7f000001, 0x7f000002, local_port, 53}, reply, now);
        streams.tick(now, [&](socket::Message& m) { assert(notify(m)); });
    }
};

inline Fixture* fixture() {
    void* memory = malloc(sizeof(Fixture));
    assert(memory);
    return new (memory) Fixture;
}

inline void destroy(Fixture* f) {
    f->~Fixture();
    free(f);
}

const resolver::Server peer{0x7f000002, 53, 2, 3};
const uint8_t question[12]{0x12, 0x34, 1};
const uint8_t reply[12]{0x12, 0x34, 0x81, 0x80};

}

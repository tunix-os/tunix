// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/tcp/server.hpp"
#include "userspace/services/network/udp/server.hpp"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <memory>

namespace {
using namespace network;
using Pool = runtime::PacketPool<8, 8192>;
Scoped6 local{{{0x20, 1, 0xd, 0xb8, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1}}, 0};
Scoped6 peer{{{0x20, 1, 0xd, 0xb8, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 2}}, 0};

struct Transport {
    unsigned sends{};
    tcp::Header last;

    bool local(Scoped6 address) {
        return address == ::local;
    }

    bool select(Scoped6 destination, Scoped6 bound, Scoped6& source, unsigned& route) {
        if (destination != peer || (bound && bound != ::local))
            return false;
        source = ::local;
        route = 0;
        return true;
    }

    bool writable(bool needs_id) {
        assert(!needs_id);
        return true;
    }

    int send(unsigned, Scoped6 source, Scoped6 destination, uint16_t, uint16_t, internet::Bytes) {
        assert(source == ::local && destination == peer);
        ++sends;
        return 0;
    }

    bool emit(Scoped6 source, Scoped6 destination, tcp::Header header, tcp::Options options,
              internet::Bytes bytes) {
        uint8_t packet[1500];
        const auto size = tcp::encode(source.address, destination.address, header, options, bytes,
                                      packet, sizeof(packet));
        assert(size && !ipv6::checksum(source.address, destination.address, 6, {packet, size}));
        last = header;
        ++sends;
        return true;
    }

    uint32_t random() {
        return 42;
    }

    [[noreturn]] void fatal() {
        abort();
    }
};

uint64_t serial = 1;

socket::Message request(socket::Operation operation, uint64_t endpoint = 0) {
    socket::Message message;
    message.request = {socket::version, operation, 0, serial++, endpoint, 42, 7, 0, 0, {}};
    return message;
}

void udp_socket() {
    udp::Bindings<16, 64, IPv6Family> bindings(1);
    Transport transport;
    socket::Tokens tokens;
    auto server =
        std::make_unique<udp::Server<Pool, Transport, IPv6Family>>(0, bindings, transport, tokens);
    auto create = request(socket::Operation::create);
    create.request.argument[0] = IPv6Family::udp_kind;
    const socket::DatagramBuffers buffers{212992, 212992};
    create.request.payload_bytes = sizeof(buffers);
    memcpy(create.data, &buffers, sizeof(buffers));
    server->request(create);
    assert(!create.reply.error && create.reply.outcome == socket::Outcome::offered);
    const auto id = create.reply.result;
    auto ack = request(socket::Operation::acknowledge, id);
    ack.request.argument[0] = create.reply.request;
    ack.request.argument[1] = create.reply.token;
    server->request(ack);
    assert(!ack.reply.error);
    auto connect = request(socket::Operation::connect, id);
    auto address = IPv6Family::encode(peer, 1234);
    memcpy(connect.data, &address, sizeof(address));
    connect.request.payload_bytes = sizeof(address);
    server->request(connect);
    assert(!connect.reply.error);
    auto send = request(socket::Operation::send, id);
    send.data[0] = 7;
    send.request.payload_bytes = 1;
    server->request(send);
    assert(!send.reply.error && transport.sends == 1);
    auto name = request(socket::Operation::peer_name, id);
    server->request(name);
    assert(!name.reply.error && name.reply.payload_bytes == sizeof(socket::Address6) &&
           !memcmp(name.data, &address, sizeof(address)));
}

void tcp_socket() {
    tcp::Directory<16, IPv6Family> directory(1);
    Transport transport;
    socket::Tokens tokens;
    auto server = std::make_unique<tcp::Server<Transport, tcp::ReceiveBuffer<65536>, IPv6Family>>(
        0, directory, transport, tokens);
    auto create = request(socket::Operation::create);
    create.request.argument[0] = IPv6Family::tcp_kind;
    server->request(create, 0);
    assert(!create.reply.error && create.reply.outcome == socket::Outcome::offered);
    const auto id = create.reply.result;
    auto ack = request(socket::Operation::acknowledge, id);
    ack.request.argument[0] = create.reply.request;
    ack.request.argument[1] = create.reply.token;
    server->request(ack, 0);
    assert(!ack.reply.error);
    auto connect = request(socket::Operation::connect, id);
    const auto address = IPv6Family::encode(peer, 1234);
    memcpy(connect.data, &address, sizeof(address));
    connect.request.payload_bytes = sizeof(address);
    server->request(connect, 0);
    assert(connect.reply.error == EINPROGRESS && transport.last.flags == tcp::syn);
    auto name = request(socket::Operation::local_name, id);
    server->request(name, 0);
    socket::Address6 result;
    memcpy(&result, name.data, sizeof(result));
    assert(!name.reply.error && name.reply.payload_bytes == sizeof(result) &&
           IPv6Family::decode(result) == local);
    // Scoped addresses with equal bits on distinct links cannot share a flow.
    Scoped6 a{{{0xfe, 0x80}}, 2}, b = a;
    b.scope = 3;
    assert(a != b && IPv6Family::hash(a, peer) != IPv6Family::hash(b, peer));
}
}

int main() {
    udp_socket();
    tcp_socket();
    puts("network IPv6 sockets: scoped identities, broker envelopes, UDP and shared TCP passed");
}

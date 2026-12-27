// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/udp/server.hpp"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

namespace {
using Pool = network::runtime::PacketPool<8, 8192>;
using namespace network;

struct Transport {
    bool room = true;
    unsigned sent{};

    bool local(uint32_t ip) {
        return ip == 0x7f000001;
    }

    bool select(uint32_t destination, uint32_t bound, uint32_t& source, unsigned& route) {
        if (destination >> 24 != 127 || (bound && !local(bound)))
            return false;
        source = 0x7f000001;
        route = 0;
        return true;
    }

    bool writable(bool) {
        return room;
    }

    int send(unsigned, uint32_t, uint32_t, uint16_t, uint16_t, internet::Bytes) {
        if (!room)
            return EAGAIN;
        ++sent;
        return 0;
    }

    [[noreturn]] void fatal() {
        abort();
    }
};

uint64_t sequence = 1;
uint64_t endpoints[8]{};

socket::Message request(socket::Operation operation, uint64_t cookie = 1) {
    socket::Message m;
    m.request = {socket::version,
                 operation,
                 0,
                 sequence++,
                 operation == socket::Operation::create ? 0 : endpoints[cookie],
                 42,
                 cookie,
                 0,
                 0,
                 {}};
    return m;
}
}

int main() {
    udp::Bindings<> bindings(7);
    Transport transport;
    Pool pool(1);
    udp::Tokens tokens;
    udp::Tokens exhausted(UINT64_MAX);
    assert(exhausted.take() == UINT64_MAX && !exhausted.take());
    udp::Server<Pool, Transport> server(0, bindings, transport, tokens);
    using Op = socket::Operation;
    auto create = request(Op::create);
    create.request.argument[0] = 2;
    const socket::DatagramBuffers buffers{212992, 212992};
    create.request.payload_bytes = sizeof(buffers);
    memcpy(create.data, &buffers, sizeof(buffers));
    server.request(create);
    endpoints[1] = create.reply.result;
    assert(!create.reply.error && create.reply.outcome == socket::Outcome::offered &&
           create.reply.token);
    // A second owner uses the same service-wide identity allocator.
    udp::Server<Pool, Transport> other_owner(1, bindings, transport, tokens);
    auto other_create = request(Op::create, 2);
    other_create.request.argument[0] = 2;
    other_create.request.payload_bytes = sizeof(buffers);
    memcpy(other_create.data, &buffers, sizeof(buffers));
    other_owner.request(other_create);
    endpoints[2] = other_create.reply.result;
    assert(!other_create.reply.error && other_create.reply.token != create.reply.token);
    auto other_cancel = request(Op::cancel, 2);
    other_cancel.request.argument[0] = other_create.reply.request;
    other_cancel.request.argument[1] = other_create.reply.token;
    other_owner.request(other_cancel);
    assert(!other_cancel.reply.error);
    auto ack = request(Op::acknowledge);
    ack.request.argument[0] = create.reply.request;
    ack.request.argument[1] = create.reply.token;
    server.request(ack);
    assert(!ack.reply.error && (ack.readiness & POLLOUT));
    server.request(ack); // Same terminal decision is idempotent.
    assert(!ack.reply.error);
    auto wrong = ack;
    wrong.request.operation = Op::cancel;
    server.request(wrong);
    assert(wrong.reply.error == EINVAL);
    auto bind = request(Op::bind);
    bind.uid = 100;
    socket::Address local{};
    internet::write32(local.address, 0x7f000001);
    internet::write16(local.port, 80);
    memcpy(bind.data, &local, sizeof(local));
    bind.request.payload_bytes = sizeof(local);
    auto malformed = bind;
    malformed.request.argument[1] = 1;
    server.request(malformed);
    assert(malformed.reply.error == EINVAL);
    server.request(bind);
    assert(bind.reply.error == EACCES);
    internet::write16(local.port, 12345);
    memcpy(bind.data, &local, sizeof(local));
    server.request(bind);
    assert(!bind.reply.error);
    auto name = request(Op::local_name);
    server.request(name);
    assert(!name.reply.error && !memcmp(name.data, &local, sizeof(local)));
    udp::Delivery<Pool> input;
    input.endpoint = endpoints[1];
    input.domain = 1;
    input.source = input.destination = 0x7f000001;
    input.source_port = 50000;
    input.destination_port = 12345;
    input.payload = pool.create("hello", 5);
    socket::Message state;
    server.input(input, state);
    assert(state.readiness & POLLIN);
    auto receive = request(Op::receive);
    receive.request.argument[0] = 2;
    server.request(receive);
    assert(receive.reply.result == 2 && receive.reply.outcome == socket::Outcome::offered &&
           !(receive.readiness & POLLIN));
    auto competing = request(Op::receive);
    competing.request.argument[0] = 1;
    server.request(competing);
    assert(competing.reply.error == EAGAIN &&
           competing.reply.outcome == socket::Outcome::rejected_no_effect);
    auto during_read = request(Op::send);
    during_read.request.argument[1] = 1;
    memcpy(during_read.data, &local, sizeof(local));
    during_read.data[sizeof(local)] = 'x';
    during_read.request.payload_bytes = sizeof(local) + 1;
    server.request(during_read);
    assert(!during_read.reply.error && during_read.reply.result == 1);
    auto control_busy = request(Op::local_name);
    server.request(control_busy);
    assert(control_busy.reply.error == EBUSY &&
           control_busy.reply.outcome == socket::Outcome::rejected_no_effect);
    auto cancel = request(Op::cancel);
    cancel.request.argument[0] = receive.reply.request;
    cancel.request.argument[1] = receive.reply.token;
    server.request(cancel);
    assert(!cancel.reply.error && (cancel.readiness & POLLIN));
    server.request(cancel);
    assert(!cancel.reply.error);
    receive = request(Op::receive);
    receive.request.argument[0] = 8;
    server.request(receive);
    assert(receive.reply.result == 5);
    server.request(cancel); // Old cancellation cannot consume the new reservation.
    assert(!cancel.reply.error);
    auto commit = request(Op::acknowledge);
    commit.request.argument[0] = receive.reply.request;
    commit.request.argument[1] = receive.reply.token;
    server.request(commit);
    assert(!commit.reply.error && !(commit.readiness & POLLIN));
    pool.collect();
    assert(pool.live() == 0 && pool.available() == 8);
    socket::Message error_state;
    server.error(endpoints[1], ECONNREFUSED, error_state);
    auto error = request(Op::get_option);
    error.request.argument[0] = 1;
    server.request(error);
    assert(error.reply.outcome == socket::Outcome::offered);
    unsigned code;
    memcpy(&code, error.data, 4);
    assert(code == ECONNREFUSED);
    // A later error must survive ACK of the earlier error snapshot.
    server.error(endpoints[1], ENETUNREACH, error_state);
    ack = request(Op::acknowledge);
    ack.request.argument[0] = error.reply.request;
    ack.request.argument[1] = error.reply.token;
    server.request(ack);
    assert(!ack.reply.error && (ack.readiness & POLLERR));
    error = request(Op::get_option);
    error.request.argument[0] = 1;
    server.request(error);
    memcpy(&code, error.data, 4);
    assert(code == ENETUNREACH);
    ack = request(Op::acknowledge);
    ack.request.argument[0] = error.reply.request;
    ack.request.argument[1] = error.reply.token;
    server.request(ack);
    assert(!ack.reply.error && !(ack.readiness & POLLERR));
    transport.room = false;
    unsigned changes = 0;
    server.refresh([&](socket::Message& m) {
        assert(!(m.readiness & POLLOUT));
        ++changes;
    });
    assert(changes == 1);
    transport.room = true;
    server.refresh([&](socket::Message& m) {
        assert(m.readiness & POLLOUT);
        ++changes;
    });
    assert(changes == 2);
    input.payload = pool.create("leased", 6);
    server.input(input, state);
    receive = request(Op::receive);
    receive.request.argument[0] = 2;
    server.request(receive);
    assert(receive.reply.outcome == socket::Outcome::offered);
    server.withdraw([](uint32_t) { return false; },
                    [&](socket::Message& m) {
                        assert(m.state_endpoint == endpoints[1] &&
                               (m.readiness & (POLLERR | POLLHUP)));
                    });
    udp::Binding retired;
    assert(!bindings.lookup(1, 0x7f000001, 12345, 0x7f000001, 50000, retired));
    commit = request(Op::acknowledge);
    commit.request.argument[0] = receive.reply.request;
    commit.request.argument[1] = receive.reply.token;
    server.request(commit);
    assert(!commit.reply.error);
    server.request(during_read);
    assert(during_read.reply.error == EADDRNOTAVAIL);
    auto release = request(Op::release);
    server.request(release);
    assert(!release.reply.error);
    server.input(input, state); // Closed identity cannot be revived by a queued delivery.
    server.request(name);
    assert(name.reply.error == EBADF);
    puts("network UDP server: offer ledger, error generations, permissions and readiness passed");
}

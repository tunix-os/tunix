#include "userspace/services/network/tcp/server.hpp"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <vector>
#include <memory>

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

int main() {
    Directory<> directory(1);
    socket::Tokens tokens;
    Transport transport;
    auto server = std::make_unique<Server<Transport, 4>>(1, directory, transport, tokens);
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
    auto bind = request(Op::bind, id);
    socket::Address a{};
    write16(a.port, 12345);
    memcpy(bind.data, &a, sizeof(a));
    bind.request.payload_bytes = sizeof(a);
    server->request(bind, 0);
    assert(!bind.reply.error);
    auto listen = request(Op::listen, id);
    listen.request.argument[0] = 2;
    server->request(listen, 0);
    assert(!listen.reply.error);
    Tuple tuple{0x7f000001, 0x7f000002, 12345, 2000};
    Binding found;
    assert(directory.lookup(tuple, found) && found.endpoint == id && found.owner == 1);
    Segment syn_packet;
    syn_packet.header = {2000, 12345, 200, 0, 32768, 0, syn};
    server->input(id, tuple, syn_packet, 1);
    assert(transport.packets.size() == 1 && transport.packets[0].flags == (syn | ack));
    Segment final;
    final.header = {2000, 12345, 201, 101, 32768, 0, ack};
    uint8_t bytes[]{1, 2, 3};
    final.payload = {bytes, 3};
    server->input(id, tuple, final, 2);
    assert(directory.lookup(tuple, found) && found.endpoint != id && found.owner == 1);
    const auto child = found.endpoint;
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
    auto receive = request(Op::receive, child, 88);
    receive.request.argument[0] = 3;
    server->request(receive, 8);
    assert(!receive.reply.error && receive.reply.result == 3 &&
           !memcmp(receive.data + sizeof(socket::Datagram), bytes, 3));
    auto invalid_cookie = request(Op::send, child, 89);
    server->request(invalid_cookie, 8);
    assert(invalid_cookie.reply.error == EBADF);
    cancel = request(Op::cancel, child, 88);
    cancel.request.argument[0] = receive.reply.request;
    cancel.request.argument[1] = receive.reply.token;
    server->request(cancel, 9);
    assert(!cancel.reply.error);
    receive = request(Op::receive, child, 88);
    receive.request.argument[0] = 3;
    server->request(receive, 10);
    assert(receive.reply.result == 3);
    commit = request(Op::acknowledge, child, 88);
    commit.request.argument[0] = receive.reply.request;
    commit.request.argument[1] = receive.reply.token;
    server->request(commit, 11);
    assert(!commit.reply.error && !(commit.readiness & POLLIN));
    auto release = request(Op::release, id);
    server->request(release, 12);
    assert(!release.reply.error && !server->contains(id));
    assert(directory.lookup(tuple, found) && found.endpoint == child); // Accepted child survives.
    server->clear();
    assert(!directory.lookup(tuple, found));
    puts("network TCP server: listener, transactional accept/read and owner identity passed");
}

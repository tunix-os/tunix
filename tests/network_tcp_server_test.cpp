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

void scenario(bool distributed, unsigned abandon = 0) {
    Directory<> directory(1);
    socket::Tokens tokens;
    Transport transport;
    auto server = std::make_unique<Server<Transport, 4>>(1, directory, transport, tokens);
    auto peer = std::make_unique<Server<Transport, 4>>(0, directory, transport, tokens);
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
    flow->input(id, tuple, syn_packet, 1);
    assert(transport.packets.size() == 1 && transport.packets[0].flags == (syn | ack));
    assert(flow->configuration_allowed([](uint32_t) { return true; }));
    assert(!flow->configuration_allowed([](uint32_t) { return false; }));
    auto close_unaccepted = [&] {
        auto close = request(Op::release, id);
        server->request(close, 2);
        assert(!close.reply.error && !server->contains(id));
        flow->tick(3, [](socket::Message&) {});
        assert(!directory.lookup(tuple, found));
        assert(flow->next_deadline() == UINT64_MAX);
    };
    if (abandon == 1) {
        close_unaccepted();
        return;
    }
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
    assert(!rcv.reply.error && rcv.reply.payload_bytes == 8 && size == 65535);
    auto snd = request(Op::get_option, child, 88);
    snd.request.argument[0] = 3;
    flow->request(snd, 12);
    memcpy(&size, snd.data, sizeof(size));
    assert(!snd.reply.error && snd.reply.payload_bytes == 8 && size == 32768);
    server->clear();
    peer->clear();
    assert(!directory.lookup(tuple, found));
}

int main() {
    scenario(false);
    scenario(true);
    for (unsigned phase = 1; phase <= 2; ++phase) {
        scenario(false, phase);
        scenario(true, phase);
    }
    puts(
        "network TCP server: local/distributed listener, transactional accept/read and owner identity passed");
}

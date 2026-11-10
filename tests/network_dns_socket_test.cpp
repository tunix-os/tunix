#include "userspace/services/network/resolver/socket_transport.hpp"
#include "userspace/services/network/udp/server.hpp"
#include "userspace/services/network/tcp/server.hpp"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

namespace {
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
    udp::Server<Pool, Fixture, 8> datagrams{0, bindings, *this, tokens};
    tcp::Server<Fixture, 4> streams{0, directory, *this, tokens};
    SocketTransport<Fixture, 2> io{*this};
    bool room = true, admitted = true;
    uint32_t entropy = 4321;
    uint64_t udp_id{}, tcp_id{}, last_cookie{};
    unsigned sends{}, releases{}, requests{}, rng_calls{};
    uint16_t local_port{};
    tcp::Header emitted;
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

    bool writable() {
        return room;
    }

    bool select(uint32_t peer, uint32_t bound, uint32_t& source, unsigned& route) {
        if (peer != 0x7f000002 || (bound && !local(bound)))
            return false;
        source = 0x7f000001;
        route = 0;
        return true;
    }

    bool admit(const resolver::Server& server, uint32_t& source) {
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
        ++sends;
        return 0;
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

    void udp_input(internet::Bytes bytes, uint32_t source = 0x7f000002, uint16_t port = 53) {
        udp::Delivery<Pool> delivery;
        delivery.endpoint = udp_id;
        delivery.domain = 1;
        delivery.source = source;
        delivery.source_port = port;
        delivery.destination = 0x7f000001;
        delivery.destination_port = local_port;
        delivery.payload = pool.create(bytes.data, bytes.size);
        assert(delivery.payload);
        socket::Message state;
        datagrams.input(delivery, state);
        if (state.state_sequence)
            assert(io.observe(state));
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
        streams.tick(now, [&](socket::Message& m) { assert(io.observe(m)); });
    }

    void handshake(uint64_t now) {
        const auto iss = emitted.sequence;
        assert(emitted.flags & tcp::syn);
        tcp::Segment reply;
        reply.header = {53, local_port, 700, iss + 1, 65535, 0, tcp::syn | tcp::ack};
        acknowledged = iss + 1;
        streams.input(tcp_id, {0x7f000001, 0x7f000002, local_port, 53}, reply, now);
        streams.tick(now, [&](socket::Message& m) { assert(io.observe(m)); });
    }
};

Fixture* fixture() {
    void* memory = malloc(sizeof(Fixture));
    assert(memory);
    return new (memory) Fixture;
}

void destroy(Fixture* f) {
    f->~Fixture();
    free(f);
}

const resolver::Server peer{0x7f000002, 53, 2, 3};
const uint8_t question[12]{0x12, 0x34, 1};
const uint8_t reply[12]{0x12, 0x34, 0x81, 0x80};

void udp_lifetime() {
    auto* f = fixture();
    SocketEvent event;
    assert(f->io.start({1, 1}, Transport::udp, peer, {question, 12}, 0) == Submission::accepted);
    assert(f->sends == 0); // start never invokes a transaction completion or sends data.
    assert(f->io.start({1, 1}, Transport::udp, peer, {question, 12}, 0) == Submission::failed);
    assert(!f->io.poll(0, 1, event) && f->sends == 1 && f->output_size == 12);
    assert(f->local_port >= 49152 && f->rng_calls == 1);
    assert(f->io.next_deadline() == UINT64_MAX);
    f->udp_input({reply, 12}, 0x7f000003); // Connected peer filtering stays in UDP.
    assert(!f->io.poll(1, 2, event));
    f->udp_input({reply, 12});
    assert(f->io.poll(2, 2, event) && !event.failed && event.attempt == (Attempt{1, 1}));
    assert(event.packet.size == 12 && !memcmp(event.packet.data, reply, 12));
    assert(!f->io.poll(3, 2, event) && f->sends == 1); // No accidental answer retransmission.
    assert(f->io.stop({1, 1}, 4) && !f->io.stop({1, 1}, 4));
    socket::Message stale;
    stale.state_endpoint = f->udp_id;
    stale.state_sequence = UINT64_MAX;
    assert(!f->io.observe(stale));
    assert(f->releases == 1);
    destroy(f);
}

void pressure_and_realm() {
    auto* f = fixture();
    SocketEvent event;
    auto wrong = peer;
    ++wrong.generation;
    assert(f->io.start({1, 1}, Transport::udp, wrong, {question, 12}, 0) == Submission::failed);
    assert(f->requests == 0);
    assert(f->io.start({1, 1}, Transport::udp, peer, {question, 12}, 0) == Submission::accepted);
    const auto internal = f->udp_id, cookie = f->last_cookie;
    socket::Message external;
    external.request = {
        socket::version, socket::Operation::create, 0, f->token(), 0, 1, cookie, 0, 0, {2, 0}};
    f->datagrams.request(external); // Same cookie in a separate realm must coexist.
    assert(!external.reply.error && external.reply.result != internal);
    auto ack = external;
    ack.request.operation = socket::Operation::acknowledge;
    ack.request.request = f->token();
    ack.request.endpoint = external.reply.result;
    ack.request.argument[0] = external.reply.request;
    ack.request.argument[1] = external.reply.token;
    f->datagrams.request(ack);
    assert(!ack.reply.error);
    ack.request.operation = socket::Operation::release;
    ack.request.request = f->token();
    ack.request.argument[0] = ack.request.argument[1] = 0;
    ack.request.endpoint = internal;
    f->datagrams.request(ack);
    assert(ack.reply.error == EBADF);
    ack.request.endpoint = external.reply.result;
    f->datagrams.request(ack);
    assert(!ack.reply.error);
    f->room = false;
    assert(!f->io.poll(0, 2, event) && !f->sends);
    assert(f->io.next_deadline() == 1000000);
    const auto before = f->requests;
    assert(!f->io.poll(999999, 2, event) && f->requests == before);
    f->room = true;
    f->datagrams.refresh([&](socket::Message& m) { assert(f->io.observe(m)); });
    assert(!f->io.poll(1000000, 2, event) && f->sends == 1);
    assert(f->io.start({2, 1}, Transport::udp, peer, {question, 12}, 0) == Submission::accepted);
    assert(f->io.start({3, 1}, Transport::udp, peer, {question, 12}, 0) == Submission::blocked);
    f->io.stop_all(1000001);
    assert(f->io.next_deadline() == UINT64_MAX && f->releases == 2);
    destroy(f);
}

void tcp_frames(bool eof) {
    auto* f = fixture();
    SocketEvent event;
    assert(f->io.start({7, 1}, Transport::tcp, peer, {question, 12}, 0) == Submission::accepted);
    assert(!f->io.poll(0, 2, event) && !f->sends);
    f->handshake(1);
    assert(!f->io.poll(2, 2, event) && f->sends == 1);
    assert(f->output_size == 14 && f->output[0] == 0 && f->output[1] == 12);
    uint8_t frames[28]{0, 12};
    memcpy(frames + 2, reply, 12);
    memcpy(frames + 14, frames, 14);
    f->tcp_input({frames, 1}, 3);
    assert(!f->io.poll(4, 2, event));
    if (eof) {
        f->tcp_input({nullptr, 0}, 5, true);
        assert(f->io.poll(6, 2, event) && event.failed && !event.packet.size);
        assert(!f->io.poll(7, 2, event));
    } else {
        f->tcp_input({frames + 1, 27}, 5);
        assert(f->io.poll(6, 2, event) && !event.failed && event.packet.size == 12);
        assert(!memcmp(event.packet.data, reply, 12));
        assert(f->io.next_deadline() == 0); // Coalesced suffix cannot wait for a new edge.
        assert(f->io.poll(7, 2, event) && !event.failed && event.packet.size == 12);
        assert(!memcmp(event.packet.data, reply, 12));
    }
    assert(f->io.stop({7, 1}, 8) && f->releases == 1);
    destroy(f);
}

void oversized_udp() {
    auto* f = fixture();
    SocketEvent event;
    assert(f->io.start({8, 1}, Transport::udp, peer, {question, 12}, 0) == Submission::accepted);
    assert(!f->io.poll(0, 2, event));
    uint8_t payload[5000]{};
    f->udp_input({payload, sizeof(payload)});
    assert(f->io.poll(1, 2, event) && event.failed && !event.packet.size);
    assert(f->io.stop({8, 1}, 2));
    destroy(f);
}

struct Driver {
    Fixture& fixture;
    uint64_t now{};
    unsigned starts{}, stops{}, completions{};

    Submission start(Attempt id, Transport mode, const resolver::Server& server, View query) {
        ++starts;
        return fixture.io.start(id, mode, server, query, now);
    }

    void stop(Attempt id) {
        assert(fixture.io.stop(id, now));
        ++stops;
    }

    Acceptance classify(const Response&) {
        return Acceptance::accept;
    }

    void complete(uint64_t id, Resolution result, const Response* response) {
        assert(id == 10 && result == Resolution::answer && response);
        assert(response->question.type == Type::a);
        ++completions;
    }
};

void udp_to_tcp_transaction() {
    auto* f = fixture();
    Driver driver{*f};
    Transaction tx;
    Name name;
    assert(Name::parse("native.example", 14, name));
    assert(tx.begin(10, name, Type::a, &peer, 1, RetryPolicy{}, 0));
    auto rng = [&] { return f->random(); };
    tx.drive(0, driver, rng);
    SocketEvent event;
    assert(!f->io.poll(0, 2, event));
    uint8_t response[512];
    size_t response_size = f->output_size - 11; // Remove the optional EDNS RR.
    memcpy(response, f->output, response_size);
    response[2] = 0x83; // QR, RD and TC: retry this exact question over TCP.
    response[3] = 0x80;
    response[10] = response[11] = 0;
    f->udp_input({response, response_size});
    assert(f->io.poll(1, 2, event));
    driver.now = 1;
    assert(tx.receive(event.attempt, event.transport, event.server, event.packet, 1, driver) ==
           Input::advanced);
    assert(driver.stops == 1);
    driver.now = 2;
    tx.drive(2, driver, rng);
    assert(driver.starts == 2);
    f->handshake(3);
    assert(!f->io.poll(4, 2, event));
    response_size = f->output_size - 2 - 11;
    memcpy(response + 2, f->output + 2, response_size);
    write16(response, response_size);
    response[4] = 0x81;
    response[5] = 0x80;
    response[12] = response[13] = 0;
    f->tcp_input({response, response_size + 2}, 5);
    assert(f->io.poll(6, 2, event) && event.transport == Transport::tcp);
    driver.now = 6;
    assert(tx.receive(event.attempt, event.transport, event.server, event.packet, 6, driver) ==
           Input::completed);
    assert(tx.done() && driver.completions == 1 && driver.stops == 2);
    assert(!f->io.poll(7, 2, event));
    destroy(f);
}

}

extern "C" int tunix_network_dns_socket_test() {
    udp_lifetime();
    pressure_and_realm();
    tcp_frames(false);
    tcp_frames(true);
    oversized_udp();
    udp_to_tcp_transaction();
    puts(
        "network DNS sockets: native UDP/TCP, scoped endpoints, offers, backpressure and framing passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dns_socket_test();
}
#endif

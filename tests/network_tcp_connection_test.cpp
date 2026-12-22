// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/tcp/connection.hpp"
#include "userspace/services/network/tcp/syncache.hpp"
#include <assert.h>
#include <deque>
#include <stdio.h>
#include <vector>

namespace {
using namespace network;
using namespace network::tcp;
using internet::Bytes;

struct Packet {
    Header header;
    Options options;
    std::vector<uint8_t> bytes;

    Segment segment() const {
        Segment s;
        s.header = header;
        s.options = options;
        s.payload = {bytes.data(), bytes.size()};
        return s;
    }
};

struct Output {
    std::deque<Packet> packets;
    bool blocked{};

    bool emit(uint32_t, uint32_t, Header h, Options o, Bytes bytes) {
        if (blocked)
            return false;
        Packet p{h, o, {}};
        if (bytes.size)
            p.bytes.assign(bytes.data, bytes.data + bytes.size);
        packets.push_back(p);
        return true;
    }

    Packet pop() {
        assert(!packets.empty());
        auto p = packets.front();
        packets.pop_front();
        return p;
    }
};

using Conn = Connection<Output>;

Segment incoming(uint32_t seq, uint32_t acknowledgement, uint8_t flags = ack,
                 uint16_t window = 32768, Bytes bytes = {}) {
    Segment s;
    s.header = {2000, 1000, seq, acknowledgement, window, 0, flags};
    s.payload = bytes;
    s.options.has_mss = flags & syn;
    s.options.mss = 1460;
    return s;
}

// Compare the same small advertised window with successful offload and a
// pre-publication refusal. Both must send exactly the same sequence prefix.
void train_credit() {
    struct Offload : Output {
        uint8_t scratch[8 * 1460];
        unsigned trains{};
        bool accept{};

        uint8_t* train_buffer(uint32_t, uint32_t, unsigned&) {
            return scratch;
        }

        bool emit_train(uint32_t src, uint32_t dst, Header h, Options o, Bytes bytes,
                        unsigned mss) {
            assert(mss == 1460 && bytes.size == 2 * mss);
            if (!accept)
                return false;
            ++trains;
            return emit(src, dst, h, o, bytes);
        }
    };

    for (bool accept : {false, true}) {
        Offload out;
        out.accept = accept;
        Connection<Offload> connection(out, 1, 2, 1000, 2000, UINT32_MAX - 2000, 0);
        connection.established(50, 2 * 1460, 1460);
        std::vector<uint8_t> bytes(8000);
        for (unsigned i = 0; i < bytes.size(); ++i)
            bytes[i] = uint8_t(i + i / 256);
        assert(connection.append({bytes.data(), bytes.size()}) == long(bytes.size()));
        unsigned count = 0;
        for (const auto& packet : out.packets) {
            assert(packet.header.sequence == uint32_t(UINT32_MAX - 1999 + count));
            assert(!memcmp(bytes.data() + count, packet.bytes.data(), packet.bytes.size()));
            count += packet.bytes.size();
        }
        assert(count == 2 * 1460 && out.trains == unsigned(accept));
        assert(connection.retained() == bytes.size());
    }
}

void receive_credit() {
    Output out;
    Conn opening(out, 1, 2, 1000, 2000, 100, 0, 65535);
    opening.active_open();
    auto syn_packet = out.pop();
    assert(syn_packet.header.window == 65535 && syn_packet.options.scale == 0);
    Conn c(out, 1, 2, 1000, 2000, 100, 0, 65535);
    c.established(UINT32_MAX - 100, 32768, 1460);
    c.ack_policy(0, false, 0);
    std::vector<uint8_t> payload(65535, 0x5a), copy(65535);
    const auto first = c.receive_next();
    c.input(incoming(first, 101, ack, 32768, {payload.data(), payload.size()}), 1);
    assert(c.readable() == 65535 && c.receive_limit() == 65535);
    assert(!out.pop().header.window); // 65536 must never wrap to a false zero/full window.
    assert(c.copy(copy.data(), copy.size()) == copy.size() && copy == payload);
    assert(c.consume(copy.size()) && out.pop().header.window == 65535);
    ReceiveBuffer<65536> sparse;
    assert(sparse.window_limit(65535));
    sparse.reset(UINT32_MAX - 16);
    uint8_t byte = 9;
    assert(!sparse.insert(sparse.next() + 65535, {&byte, 1}, false));
    assert(sparse.insert(sparse.next() + 65534, {&byte, 1}, false));
    assert(!sparse.window_limit(32768)); // Cannot shrink retained out-of-order data.
}

// Large receive storage negotiates from its ceiling, not its initial funding.
void scaled_receive_credit() {
    using LargeReceive = ReceiveBuffer<1048576, PooledReceiveStorage<>>;
    using LargeConn = Connection<Output, LargeReceive>;
    ReceiveBudget budget(100 * sizeof(ReceiveChunk));
    ReceivePool pool(budget);
    pool.request(5); // Initial 64-KiB credit plus alignment slack.
    pool.service();
    pool.collect();
    Output out;
    LargeConn c(out, 1, 2, 1000, 2000, 100, 0, 65535, &pool, 1048576);
    c.active_open();
    auto initial = out.pop();
    assert(initial.options.has_scale && initial.options.scale == 5);
    assert(initial.header.window == 65535); // SYN is never shifted.
    // Retransmission keeps scale and initial credit frozen.
    c.tick(second);
    auto retry = out.pop();
    assert(retry.options.scale == 5 && retry.header.window == 65535);
    auto sa = incoming(UINT32_MAX - 1000, 101, syn | ack, 100);
    sa.options.has_scale = true;
    sa.options.scale = 7;
    c.input(sa, second + 1);
    assert(c.state() == State::established);
    auto final = out.pop();
    assert(!final.options.has_scale && final.header.window == (65535 >> 5));
    // The peer's SYN window of 100 bytes was not shifted by its scale of seven.
    std::vector<uint8_t> tx(1000, 0x3c);
    assert(c.append({tx.data(), tx.size()}) == long(tx.size()));
    assert(out.pop().bytes.size() == 100);
    assert(!c.grow_receive(1048576)); // No backing, no publication.
    assert(out.packets.empty() && c.receive_limit() == 65535);
    pool.service();
    pool.collect();
    assert(c.grow_receive(1048576));
    auto expanded = out.pop();
    assert(expanded.header.window == 32768 && c.receive_limit() == 1048576);
    const auto first = c.receive_next();
    std::vector<uint8_t> payload(1048576, 0x5a), copy(payload.size());
    c.input(incoming(first, 101, ack, 0, {payload.data(), payload.size()}), second + 2);
    assert(c.readable() == payload.size() && c.receive_occupied() == payload.size());
    assert(pool.zero_windows() == 1);
    assert(!out.pop().header.window);
    assert(c.copy(copy.data(), copy.size()) == copy.size() && copy == payload);
    assert(c.consume(copy.size()));
    assert(out.pop().header.window == 32768);
    assert(!c.grow_receive(1048577));
    // Lowering a target cannot reclaim previously advertised backing. Drain the
    // old promise before trim, while preserving byte contents and window wrap.
    assert(c.configure_receive(32768, false));
    assert(c.receive_target() == 32768 && c.receive_limit() == 1048576);
    out.packets.clear();
    const unsigned drain = 1048576 - 32768;
    c.input(incoming(c.receive_next(), 101, ack, 0, {payload.data(), drain}), second + 3);
    assert(c.readable() == drain);
    assert(c.consume(drain));
    assert(c.receive_limit() == 32768 && pool.borrowed() == 3);
    out.packets.clear();

    ReceivePool fallback_pool(budget);
    fallback_pool.request(5);
    fallback_pool.service();
    fallback_pool.collect();
    Output fallback_out;
    LargeConn fallback(fallback_out, 1, 2, 1000, 2000, 100, 0, 65535, &fallback_pool, 1048576);
    fallback.active_open();
    (void)fallback_out.pop();
    fallback.input(incoming(200, 101, syn | ack, 32768), 1);
    assert(fallback_out.pop().header.window == 65535);
    assert(!fallback.grow_receive(65536)); // Peer omitted WS: both directions unscaled.
    // Passive and simultaneous opens must emit the frozen local option rather
    // than mirroring the peer's exponent. Each direction has its own scale.
    ReceivePool passive_pool(budget), simultaneous_pool(budget);
    passive_pool.request(5);
    simultaneous_pool.request(5);
    passive_pool.service();
    simultaneous_pool.service();
    passive_pool.collect();
    simultaneous_pool.collect();
    Output po, so;
    LargeConn passive(po, 1, 2, 1000, 2000, 100, 0, 65535, &passive_pool, 1048576);
    auto peer_syn = incoming(200, 0, syn, 123);
    peer_syn.options.has_scale = true;
    peer_syn.options.scale = 3;
    passive.passive_open(peer_syn);
    auto synack = po.pop();
    assert(synack.header.window == 65535 && synack.options.scale == 5);
    passive.input(peer_syn, second);
    auto duplicate = po.pop();
    assert(duplicate.options.scale == 5 && duplicate.header.window == 65535);
    passive.input(incoming(201, 101, ack, 100), second + 1);
    assert(passive.state() == State::established);

    LargeConn simultaneous(so, 1, 2, 1000, 2000, 100, 0, 65535, &simultaneous_pool, 262144);
    simultaneous.active_open();
    assert(so.pop().options.scale == 3);
    simultaneous.input(peer_syn, 1);
    synack = so.pop();
    assert(synack.options.scale == 3 && synack.header.window == 65535);
    peer_syn.header.flags |= ack;
    peer_syn.header.acknowledgement = 101;
    simultaneous.input(peer_syn, 2);
    assert(simultaneous.state() == State::established);
    assert(so.pop().header.window == (65535 >> 3));
}

// Low shared budget can fund only a prefix. Keep the target and grow again
// after the budget is raised, without allocating on a packet-owner turn.
void partial_receive_funding() {
    using Buffer = ReceiveBuffer<1048576, PooledReceiveStorage<>>;
    ReceiveBudget budget(24 * sizeof(ReceiveChunk));
    ReceivePool pool(budget);
    pool.request(5);
    pool.service();
    pool.collect();
    Output output;
    Connection<Output, Buffer> c(output, 1, 2, 1000, 2000, 100, 0, 65535, &pool, 1048576);
    c.active_open();
    auto synack = incoming(200, 101, syn | ack, 65535);
    synack.options.has_scale = true;
    c.input(synack, 1);
    assert(c.configure_receive(1048576, false));
    pool.service();
    pool.collect();
    c.tick(2);
    assert(c.receive_limit() > 65535 && c.receive_limit() < c.receive_target());
    assert(c.receive_target() == 1048576 && pool.cached() >= Buffer::funding_chunks(65535));
    for (unsigned i = 0; i < 100; ++i)
        c.tick(3 + i);
    assert(pool.growth_denied() == 1);
    budget.limit(100 * sizeof(ReceiveChunk));
    c.tick(104);
    pool.service();
    pool.collect();
    c.tick(105);
    assert(c.receive_limit() == 1048576);
}

void receive_autosizing(bool passive) {
    using LargeReceive = ReceiveBuffer<1048576, PooledReceiveStorage<>>;
    ReceiveBudget budget(65 * sizeof(ReceiveChunk));
    ReceivePool pool(budget);
    pool.request(65);
    pool.service();
    pool.collect();
    Output out;
    Connection<Output, LargeReceive> c(out, 1, 2, 1000, 2000, 100, 0, 65535, &pool, 1048576);
    assert(c.configure_receive(65535, true));
    if (passive) {
        auto peer = incoming(200, 0, syn, 65535);
        peer.options.has_scale = true;
        peer.options.scale = 5;
        c.passive_open(peer);
        c.input(incoming(201, 101, ack, 65535), 1000000); // No local payload to sample.
    } else {
        c.active_open();
        (void)out.pop();
        auto sa = incoming(200, 101, syn | ack, 65535);
        sa.options.has_scale = true;
        sa.options.scale = 5;
        c.input(sa, 1000000);
    }
    out.packets.clear();
    std::vector<uint8_t> data(30000, 0x2a);
    c.input(incoming(c.receive_next(), 101, ack, 65535, {data.data(), data.size()}), 1000001);
    assert(c.consume(30000)); // Start a fresh interval after the initial handshake.
    c.input(incoming(c.receive_next(), 101, ack, 65535, {data.data(), data.size()}), 1000002);
    assert(c.consume(30000));
    c.input(incoming(c.receive_next(), 101, ack, 65535, {data.data(), 1000}), 2000000);
    assert(c.receive_target() == 98302);
    c.tick(2000000);
    assert(c.receive_limit() == 98302 && pool.growth());
}

// Rounded windows may retain an older credit anchor, but PAWS must still use
// the latest ACK actually emitted when choosing a timestamp to echo.
void rounded_ack_history() {
    Output out;
    Conn c(out, 1, 2, 1000, 2000, 100, 0, 65535, nullptr, 65536);
    c.active_open();
    out.packets.clear();
    auto peer = incoming(200, 101, syn | ack, 32768);
    peer.options.has_scale = true;
    peer.options.scale = 1;
    peer.options.has_timestamp = true;
    peer.options.timestamp = 1000;
    c.input(peer, 1);
    out.packets.clear();
    std::vector<uint8_t> bytes(32767, 0x42);
    for (unsigned i = 0; i < 2; ++i) {
        peer = incoming(c.receive_next(), 101, ack, 32768, {bytes.data(), bytes.size()});
        peer.options.has_timestamp = true;
        peer.options.timestamp = 1001 + i;
        c.input(peer, 2 + i);
        assert(out.pop().options.echo == 1001 + i);
    }
    peer = incoming(c.receive_next(), 101, ack, 32768, {bytes.data(), 1});
    peer.options.has_timestamp = true;
    peer.options.timestamp = 1003;
    c.input(peer, 4);
    assert(c.readable() == 65535 && out.pop().options.echo == 1003);
}

void buffers() {
    SendBuffer<16> send;
    send.reset(0xfffffffc);
    uint8_t bytes[32];
    for (unsigned i = 0; i < sizeof(bytes); ++i)
        bytes[i] = i;
    assert(send.append({bytes, 32}) == 16 && send.available() == 0);
    uint8_t out[32]{};
    assert(send.copy(0, out, 32) == 12 && out[0] == 4 && out[11] == 15);
    assert(!send.acknowledge(13) && !send.acknowledge(0xfffffffb));
    assert(send.acknowledge(4) && send.size() == 8);
    assert(send.append({bytes + 16, 8}) == 8);
    assert(send.copy(4, out, 32) == 16 && out[0] == 8 && out[15] == 23);
    assert(send.acknowledge(20) && !send.size());

    ReceiveBuffer<16> receive;
    receive.reset(0xfffffffc);
    assert(receive.insert(4, {bytes + 8, 8}, false));
    assert(!receive.size() && receive.window() == 16);
    // Duplicate/overlap bytes cannot replace the first accepted values.
    assert(receive.insert(0, {bytes + 4, 12}, false));
    uint8_t bad[16]{};
    assert(!receive.insert(0, {bad, 12}, false));
    assert(receive.insert(0xfffffffc, {bytes, 4}, false));
    assert(receive.size() == 16 && receive.next() == 12 && !receive.window());
    assert(!receive.insert(12, {}, true)); // FIN outside the advertised window.
    assert(receive.copy(out, sizeof(out)) == 16 && !memcmp(out, bytes, 16));
    assert(!receive.consume(17) && receive.consume(8));
    assert(receive.insert(12, {}, true) && receive.eof());
    assert(receive.next() == 13 && receive.size() == 8);
    assert(receive.consume(8) && !receive.size() && !receive.window());

    receive.reset(100);
    assert(receive.insert(104, {bytes + 4, 4}, true));
    assert(!receive.eof());
    assert(receive.insert(100, {bytes, 4}, false));
    assert(receive.eof() && receive.size() == 8 && receive.next() == 109);
}

// Ordered copies exercise every bitmap-byte alignment and both ring wrap edges.
// Duplicate bytes retain their first arrival, including after a partial consume.
void ordered_receive_ranges() {
    uint8_t data[48], result[32], wrong[32]{};
    for (unsigned i = 0; i < sizeof(data); ++i)
        data[i] = uint8_t(i + 1);
    for (unsigned offset = 0; offset < 32; ++offset)
        for (unsigned count = 1; count <= 16; ++count) {
            ReceiveBuffer<16> r;
            const uint32_t start = 0xfffffff0u + offset;
            r.reset(start);
            assert(r.insert(start, {data, count}, false));
            assert(!r.insert(start, {wrong, count}, false));
            assert(r.copy(result, sizeof(result)) == count && !memcmp(result, data, count));
            const unsigned removed = count / 2;
            assert(r.consume(removed));
            const unsigned extra = 16 - count + removed;
            if (extra)
                assert(r.insert(start + count, {data + count, extra}, false));
            assert(r.size() == 16 && !r.window());
            assert(r.copy(result, sizeof(result)) == 16 && !memcmp(result, data + removed, 16));
            assert(r.consume(16) && !r.size());
            assert(r.insert(start + count + extra, {data + 32, 8}, true));
            assert(r.eof() && r.copy(result, sizeof(result)) == 8);
            assert(!memcmp(result, data + 32, 8));
        }
}

void ack_policy() {
    constexpr uint64_t delay = 20000000;
    uint8_t bytes[1460]{};
    {
        Output out;
        Conn c(out, 1, 2, 1000, 2000, 100, 0);
        c.established(200, 32768, 1460);
        c.ack_policy(delay, true, 0);
        c.input(incoming(201, 101, ack, 32768, {bytes, sizeof(bytes)}), 1);
        assert(out.packets.empty() && c.next_deadline() == delay + 1);
        c.tick(delay);
        assert(out.packets.empty());
        c.input(incoming(1661, 101, ack, 32768, {bytes, sizeof(bytes)}), delay);
        assert(out.packets.size() == 1 && out.pop().header.acknowledgement == 3121);
        assert(c.next_deadline() == UINT64_MAX);
        c.input(incoming(3121, 101, ack, 32768, {bytes, sizeof(bytes)}), delay + 1);
        c.tick(2 * delay + 1);
        assert(out.packets.size() == 1 && out.pop().header.acknowledgement == 4581);
    }
    {
        Output out;
        Conn c(out, 1, 2, 1000, 2000, 100, 0);
        c.established(200, 32768, 1460);
        c.ack_policy(delay, true, 0);
        c.input(incoming(201, 101, ack, 32768, {bytes, sizeof(bytes)}), 1);
        // A successful response carries the ACK and cancels its separate timer.
        assert(c.append({bytes, 3}) == 3 && out.packets.size() == 1);
        const auto reply = out.pop();
        assert(reply.bytes.size() == 3 && reply.header.acknowledgement == 1661);
        c.tick(delay + 1);
        assert(out.packets.empty());
    }
    {
        Output out;
        Conn c(out, 1, 2, 1000, 2000, 100, 0);
        c.established(200, 32768, 1460);
        c.ack_policy(delay, true, 0);
        c.input(incoming(201, 101, ack, 32768, {bytes, sizeof(bytes)}), 1);
        // Duplicates are immediate, not another delay or another accepted copy.
        c.input(incoming(201, 101, ack, 32768, {bytes, sizeof(bytes)}), 2);
        assert(out.packets.size() == 1 && out.pop().header.acknowledgement == 1661);
        assert(c.readable() == sizeof(bytes));
        c.input(incoming(3121, 101, ack, 32768, {bytes, sizeof(bytes)}), 3);
        assert(out.packets.size() == 1 && out.pop().header.acknowledgement == 1661);
        c.input(incoming(1661, 101, ack, 32768, {bytes, sizeof(bytes)}), 4);
        assert(out.packets.size() == 1 && out.pop().header.acknowledgement == 4581);
        c.input(incoming(4581, 101, uint8_t(ack | push), 32768, {bytes, 1}), 5);
        assert(out.packets.size() == 1);
        out.pop(); // Short input remains immediate.
        c.input(incoming(4582, 101, uint8_t(ack | fin), 32768, {bytes, sizeof(bytes)}), 6);
        assert(c.eof() && out.packets.size() == 1 && !out.pop().header.window);
        assert(c.consume(c.readable()) && out.packets.empty());
    }
    {
        Output out;
        Conn c(out, 1, 2, 1000, 2000, 100, 0);
        c.established(200, 32768, 1460);
        c.ack_policy(delay, true, 0);
        c.input(incoming(201, 101, ack, 32768, {bytes, sizeof(bytes)}), 1);
        c.ack_policy(2 * delay, true, 5);
        assert(c.next_deadline() == delay + 1); // A policy change cannot postpone this ACK.
        c.ack_policy(0, true, 6);
        assert(out.packets.size() == 1);
        out.pop();
        c.ack_policy(delay, true, 7);
        c.input(incoming(1661, 101, ack, 32768, {bytes, sizeof(bytes)}), 8);
        out.blocked = true;
        c.tick(delay + 8);
        assert(out.packets.empty() && c.next_deadline() == UINT64_MAX);
        out.blocked = false;
        c.flush();
        assert(out.packets.size() == 1 && out.pop().header.acknowledgement == 3121);
        c.tick(2 * delay + 8);
        assert(out.packets.empty());
    }
    {
        Output out;
        Conn c(out, 1, 2, 1000, 2000, 100, 0);
        c.established(200, 32768, 1460);
        c.ack_policy(0, true, 0);
        for (unsigned total = 0; total < 32768 - sizeof(bytes);) {
            const auto n = 32768 - sizeof(bytes) - total < sizeof(bytes)
                               ? 32768 - sizeof(bytes) - total
                               : sizeof(bytes);
            c.input(incoming(c.receive_next(), 101, ack, 32768, {bytes, n}), total + 1);
            out.packets.clear();
            total += n;
        }
        c.ack_policy(delay, true, 40000);
        c.input(incoming(c.receive_next(), 101, ack, 32768, {bytes, sizeof(bytes)}), 40001);
        assert(out.packets.size() == 1 && !out.pop().header.window);
        assert(c.next_deadline() == UINT64_MAX); // Do not delay announcing a closed window.
    }
    {
        Output out;
        Conn c(out, 1, 2, 1000, 2000, 100, 0);
        c.established(200, 32768, 1460);
        c.ack_policy(delay, true, 0);
        // The peer may send less than the MSS it advertised: Slirp sends 1440.
        c.input(incoming(201, 101, ack, 32768, {bytes, 1440}), 1);
        assert(out.packets.empty());
        c.input(incoming(1641, 101, ack, 32768, {bytes, 1440}), 2);
        assert(out.packets.size() == 1 && out.pop().header.acknowledgement == 3081);
    }
    {
        Output out;
        Conn c(out, 1, 2, 1000, 2000, 100, 0);
        c.established(200, 32768, 1460);
        c.ack_policy(delay, true, 0);
        for (unsigned n = 0; n < 20; ++n) {
            c.input(incoming(c.receive_next(), 101, ack, 32768, {bytes, 1440}), n + 1);
            out.packets.clear();
        }
        c.input(incoming(c.receive_next(), 101, ack, 32768, {bytes, 1440}), 21);
        assert(out.packets.empty() && c.next_deadline() == delay + 21);
        assert(c.consume(1) && out.packets.empty()); // Tiny growth may ride the delayed ACK.
        assert(c.consume(c.readable()) && out.packets.size() == 1);
        const auto reopened = out.pop();
        assert(reopened.header.acknowledgement == c.receive_next() &&
               reopened.header.window == 32768);
        assert(c.next_deadline() == UINT64_MAX); // Significant growth cancels the delay.
    }
    {
        Output out;
        Conn c(out, 1, 2, 1000, 2000, 100, 0);
        c.established(0xfffffff0, 32768, 1460);
        c.ack_policy(0, true, 0);
        uint32_t right = c.receive_next() + 32768;
        for (unsigned total = 0; total < 32768;) {
            const auto n = 32768 - total < sizeof(bytes) ? 32768 - total : sizeof(bytes);
            c.input(incoming(c.receive_next(), 101, ack, 32768, {bytes, n}), total + 1);
            assert(out.packets.size() == 1);
            const auto p = out.pop();
            assert(p.header.acknowledgement + p.header.window == right);
            total += n;
        }
        assert(!out.packets.size());
        assert(c.consume(1) && out.packets.empty()); // Do not open a one-byte silly window.
        assert(c.consume(1459) && out.packets.size() == 1);
        assert(out.pop().header.window == 1460);
        assert(c.consume(1) && out.packets.empty());
        assert(c.consume(8192) && out.packets.size() == 1);
        assert(out.pop().header.window == 9653);
    }
}

void recovery() {
    Rto rto;
    assert(rto.interval() == second);
    rto.sample(second / 10);
    assert(rto.interval() == 3 * second / 10);
    rto.backoff();
    assert(rto.interval() == 6 * second / 10);
    rto.progress();
    assert(rto.interval() == 3 * second / 10);
    for (unsigned i = 0; i < 100; ++i)
        rto.backoff();
    assert(rto.interval() == 64 * second);
    rto.sample(0);
    assert(rto.interval() >= second / 5);
    assert(deadline(UINT64_MAX - 1, second) == UINT64_MAX);

    NewReno reno;
    reno.initialize(1000);
    assert(reno.window() == 10000);
    assert(!reno.acknowledged(1000, 1000, false) && reno.window() == 10000);
    assert(!reno.acknowledged(2000, 1000, true) && reno.window() == 11000);
    assert(!reno.duplicate(10000, 8000));
    assert(!reno.duplicate(10000, 8000));
    assert(reno.duplicate(10000, 8000) && reno.recovering());
    assert(reno.threshold() == 4000 && reno.window() == 7000);
    assert(reno.acknowledged(4000, 2000, true) && reno.recovering());
    assert(reno.window() == 6000);
    assert(!reno.acknowledged(10000, 6000, true) && !reno.recovering());
    assert(reno.window() == 4000);
    reno.timeout(8000, 6000, true);
    assert(reno.window() == 1000 && reno.threshold() == 3000);
}

void handshake() {
    Output ao, bo;
    Conn a(ao, 1, 2, 1000, 2000, 0xffffffff, 0);
    Conn b(bo, 2, 1, 2000, 1000, 100, 0);
    assert(a.next_deadline() == UINT64_MAX);
    a.active_open();
    assert(a.next_deadline() == second);
    auto p = ao.pop();
    assert(p.header.flags == syn && p.header.sequence == 0xffffffff);
    b.passive_open(p.segment());
    p = bo.pop();
    assert(p.header.flags == (syn | ack) && p.header.acknowledgement == 0);
    a.input(p.segment(), 1000000);
    assert(a.state() == State::established);
    b.input(ao.pop().segment(), 2000000);
    assert(b.state() == State::established && !a.retained());
    assert(a.next_deadline() == UINT64_MAX && b.next_deadline() == UINT64_MAX);
    uint8_t bytes[]{1, 2, 3};
    assert(a.append({bytes, 3}) == 3);
    p = ao.pop();
    assert(p.header.sequence == 0 && a.retained() == 3);
    b.input(p.segment(), 3000000);
    assert(b.readable() == 3);
    a.input(bo.pop().segment(), 4000000);
    assert(a.retained() == 0);
    uint8_t out[3];
    assert(b.copy(out, 3) == 3 && !memcmp(out, bytes, 3));
    assert(b.copy(out, 3) == 3); // A cancelled receive offer consumes nothing.
    assert(b.consume(3) && !b.readable());
    a.input(bo.pop().segment(), 5000000);
    a.shutdown(1);
    b.input(ao.pop().segment(), 6000000);
    assert(b.eof() && b.state() == State::close_wait && b.writable());
    a.input(bo.pop().segment(), 7000000);
    assert(a.state() == State::fin_wait_2);
    // A live application may wait indefinitely for its peer's half-close.
    a.tick(100 * second);
    assert(a.state() == State::fin_wait_2);
    b.shutdown(1);
    p = bo.pop();
    a.input(p.segment(), 101 * second);
    assert(a.state() == State::time_wait);
    b.input(ao.pop().segment(), 102 * second);
    assert(b.state() == State::closed);
    a.input(p.segment(), 150 * second); // Duplicate FIN restarts TIME_WAIT.
    ao.packets.clear();
    a.input(incoming(a.receive_next(), a.maximum()), 151 * second);
    assert(ao.packets.empty()); // TIME_WAIT must not produce an ACK loop.
    a.tick(209 * second);
    assert(a.state() == State::time_wait);
    a.tick(210 * second);
    assert(a.state() == State::closed);
}

void loss_and_backpressure() {
    Output output;
    Conn c(output, 1, 2, 1000, 2000, 100, 0);
    c.active_open();
    output.pop(); // Lost SYN.
    output.blocked = true;
    for (unsigned i = 0; i < 100; ++i)
        c.tick(second + i);
    assert(c.state() == State::syn_sent);
    output.blocked = false;
    c.tick(2 * second);
    assert(output.pop().header.flags == syn);
    c.input(incoming(200, 101, syn | ack), 2 * second + 1);
    assert(c.state() == State::established);
    output.packets.clear();
    uint8_t bytes[2000]{};
    assert(c.append({bytes, 3}) == 3);
    assert(output.pop().bytes.size() == 3);
    output.blocked = true;
    assert(c.append({bytes, 2000}) == 2000);
    // A retransmission must not send unsent bytes as part of the old flight.
    c.tick(10 * second);
    for (unsigned i = 0; i < 100; ++i)
        c.tick(10 * second + i);
    assert(c.state() == State::established && c.retained() == 2003);
    output.blocked = false;
    c.tick(11 * second);
    auto p = output.pop();
    assert(p.header.sequence == 101 && p.bytes.size() == 3);
    // Cumulative ACK frees exactly accepted bytes; an ACK for unsent data cannot.
    auto maximum = c.maximum();
    c.input(incoming(201, maximum + 1), 11 * second + 1);
    assert(c.retained() == 2003);
    output.packets.clear();
    c.input(incoming(201, maximum), 11 * second + 2);
    assert(c.retained() == 2003 - (maximum - 101));
}

void retransmit_and_reassembly() {
    Output output;
    Conn c(output, 1, 2, 1000, 2000, 100, 0);
    c.established(200, 32768, 1000);
    uint8_t bytes[6000];
    for (unsigned i = 0; i < sizeof(bytes); ++i)
        bytes[i] = uint8_t(i);
    assert(c.append({bytes, sizeof(bytes)}) == 6000);
    assert(output.packets.size() == 6);
    output.packets.clear();
    for (unsigned i = 0; i < 3; ++i)
        c.input(incoming(201, 101), i + 1);
    auto p = output.pop();
    assert(p.header.sequence == 101 && p.bytes.size() == 1000);
    c.input(incoming(201, 1101), 4); // Partial ACK retransmits next hole.
    p = output.pop();
    assert(p.header.sequence == 1101 && p.bytes.size() == 1000 && c.retained() == 5000);
    c.input(incoming(201, 6101), 5);
    assert(!c.retained());
    c.input(incoming(204, 6101, ack, 32768, {bytes + 3, 3}), 6);
    assert(!c.readable());
    c.input(incoming(201, 6101, ack, 32768, {bytes, 4}), 7);
    assert(c.readable() == 6);
    uint8_t out[6];
    assert(c.copy(out, 6) == 6 && !memcmp(out, bytes, 6));
    assert(c.consume(6));
    c.input(incoming(207, 6101, fin | ack), 8);
    assert(c.eof() && c.state() == State::close_wait);
}

void reset_and_persist() {
    Output output;
    Conn c(output, 1, 2, 1000, 2000, 100, 0);
    c.established(200, 0, 1460);
    uint8_t bytes[]{1, 2, 3};
    assert(c.append({bytes, 3}) == 3 && output.packets.empty());
    c.tick(second);
    auto probe = output.pop();
    assert(probe.header.sequence == 101 && probe.bytes.size() == 1 && c.retained() == 3);
    c.input(incoming(201, 101, ack, 0), second + 1);
    assert(output.packets.empty());
    c.tick(3 * second);
    assert(output.pop().bytes.size() == 1);
    c.input(incoming(201, 102), 3 * second + 1);
    assert(c.retained() == 2 && !output.packets.empty());
    output.packets.clear();
    c.input(incoming(202, 0, rst), 3 * second + 2);
    assert(c.state() == State::established && output.pop().header.flags == ack);
    c.input(incoming(201, 0, rst), 3 * second + 3);
    assert(c.state() == State::closed && c.error() == ECONNRESET);
    c.clear_error();
    assert(c.append({bytes, 3}) == -EPIPE);

    Output refused;
    Conn d(refused, 1, 2, 1000, 2000, 100, 0);
    d.active_open();
    d.input(incoming(0, 100, rst | ack), 1);
    assert(d.state() == State::syn_sent);
    d.input(incoming(0, 101, rst | ack), 2);
    assert(d.state() == State::closed && d.error() == ECONNREFUSED);
}

void negotiation() {
    Output output;
    Conn c(output, 1, 2, 1000, 2000, 100, second);
    c.active_open();
    auto syn_packet = output.pop();
    assert(syn_packet.options.has_scale && syn_packet.options.has_timestamp &&
           syn_packet.options.sack_permitted);
    auto peer = incoming(200, 101, syn | ack, 100);
    peer.options.has_scale = true;
    peer.options.scale = 3;
    peer.options.has_timestamp = true;
    peer.options.timestamp = 1000;
    peer.options.sack_permitted = true;
    c.input(peer, second + 1);
    assert(c.state() == State::established);
    auto reply = output.pop();
    assert(reply.options.has_timestamp && reply.options.echo == 1000);
    uint8_t bytes[3000]{};
    assert(c.append({bytes, sizeof(bytes)}) == 3000);
    assert(output.pop().bytes.size() == 100); // SYN window is not scaled.
    assert(output.packets.empty());
    peer = incoming(201, 201, ack, 100);
    peer.options.has_timestamp = true;
    peer.options.timestamp = 1001;
    c.input(peer, second + 2);
    assert(output.pop().bytes.size() == 800); // Ordinary window is scaled.
    output.packets.clear();
    const auto retained = c.retained();
    peer.header.acknowledgement = c.maximum();
    peer.options.timestamp = 999;
    c.input(peer, second + 3);
    assert(c.retained() == retained); // PAWS prevents stale ACK side effects.
    assert(output.pop().header.flags == ack);
    peer.options.timestamp = 1002;
    c.input(peer, second + 4);
    assert(c.retained() < retained);
    output.packets.clear();
    peer = incoming(204, c.unacknowledged(), ack, 100, {bytes, 3});
    peer.options.has_timestamp = true;
    peer.options.timestamp = 1003;
    c.input(peer, second + 5);
    reply = output.pop();
    assert(reply.options.sacks == 1 && reply.options.blocks[0].first == 204 &&
           reply.options.blocks[0].last == 207);
    // A stale reset is handled by exact sequence validation, not TS negotiation.
    peer = incoming(201, 0, rst);
    c.input(peer, second + 6);
    assert(c.error() == ECONNRESET);
}

void selective_ack() {
    SendBuffer<32> send;
    send.reset(0xfffffff0);
    uint8_t bytes[32]{};
    assert(send.append({bytes, 32}) == 32);
    assert(!send.sack({0xfffffff0, 0}, 0xfffffff0, 16));
    assert(!send.sack({0, 17}, 0xfffffff0, 16));
    assert(!send.sack({1, 0}, 0xfffffff0, 16));
    assert(send.sack({0, 8}, 0xfffffff0, 16));
    assert(send.size() == 32 && send.sacked(0) && send.sacked(7) && !send.sacked(8));
    assert(send.acknowledge(4) && send.sacked(4) && !send.sacked(0));
    send.clear_sacks();
    assert(!send.sacked(4) && send.size() == 12);

    ReceiveBuffer<32> receive;
    receive.reset(100);
    receive.insert(104, {bytes, 4}, false);
    receive.insert(112, {bytes, 4}, false);
    Sack sacks[4];
    assert(receive.sacks(sacks, 4) == 2 && sacks[0].first == 112 && sacks[1].first == 104);
    receive.insert(108, {bytes, 4}, false);
    assert(receive.sacks(sacks, 4) == 1 && sacks[0].first == 104 && sacks[0].last == 116);
    receive.insert(100, {bytes, 4}, false);
    assert(receive.sacks(sacks, 4) == 0 && receive.size() == 16);

    // The oldest block falls outside the four reported entries. Extending
    // from its right neighbor must recover the full contiguous run, even
    // when the sequence space wraps. FIN clips already queued higher data.
    constexpr uint32_t base = UINT32_MAX - 6;
    receive.reset(base);
    for (unsigned off = 2; off <= 18; off += 4)
        assert(receive.insert(base + off, {bytes, 2}, false));
    assert(receive.sacks(sacks, 4) == 4 && sacks[0].first == base + 18);
    assert(receive.insert(base + 4, {bytes, 2}, false));
    assert(receive.sacks(sacks, 4) == 4 && sacks[0].first == base + 2 && sacks[0].last == base + 8);
    assert(receive.insert(base + 7, {}, true));
    assert(receive.sacks(sacks, 4) == 1 && sacks[0].last == base + 7);
}

void fin_zero_window_and_nagle() {
    Output output;
    Conn c(output, 1, 2, 1000, 2000, 100, 0);
    c.established(200, 32768, 1460);
    uint8_t bytes[]{1, 2, 3};
    assert(c.append({bytes, 3}) == 3);
    output.pop();
    assert(c.append({bytes, 3}) == 3 && output.packets.empty());
    c.nodelay(true);
    assert(output.pop().bytes.size() == 3);
    c.shutdown(1);
    assert(output.pop().header.flags == (fin | ack));
    c.input(incoming(201, 101, ack, 0), 1);
    c.tick(second + 1);
    auto probe = output.pop();
    assert(probe.bytes.size() == 1 && !(probe.header.flags & fin));
    c.input(incoming(201, 107, ack, 0), second + 2);
    c.tick(3 * second + 1);
    probe = output.pop();
    assert(probe.bytes.empty() && probe.header.sequence == 106);
    c.input(incoming(201, 107, ack, 32768), 3 * second + 2);
    assert(output.pop().header.flags == (fin | ack));
    c.input(incoming(201, 108), 3 * second + 3);
    auto closing = incoming(201, 108, ack | fin, 32768, {bytes, 3});
    c.input(closing, 3 * second + 4);
    assert(c.state() == State::time_wait && c.readable() == 3);
    output.packets.clear();
    assert(c.consume(3) && output.packets.empty());
}

void timeout_flight_recovery() {
    Output output;
    Conn c(output, 1, 2, 1000, 2000, 100, 0);
    c.established(200, 32768, 1000);
    uint8_t bytes[5000]{};
    assert(c.append({bytes, sizeof(bytes)}) == sizeof(bytes));
    c.shutdown(1);
    output.packets.clear(); // Lose the entire original flight, including FIN.
    const auto maximum = c.maximum();
    c.tick(second);
    uint32_t next = 101;
    bool finish = false;
    for (unsigned budget = 0; budget < 16 && !finish; ++budget) {
        assert(!output.packets.empty());
        auto packet = output.pop();
        assert(packet.header.sequence == next);
        next += packet.bytes.size() + bool(packet.header.flags & fin);
        finish = packet.header.flags & fin;
        c.input(incoming(201, next), second + budget + 1);
        assert(c.maximum() == maximum); // Recovery must not shrink the ACK bound.
    }
    assert(finish && !c.retained() && c.state() == State::fin_wait_2);
}

void path_mtu() {
    Output output;
    Conn c(output, 1, 2, 1000, 2000, 100, 0);
    c.established(200, 32768, 1460);
    uint8_t bytes[3000]{};
    assert(c.append({bytes, sizeof(bytes)}) == sizeof(bytes));
    output.packets.clear();
    c.path_error(99, EMSGSIZE, 200);
    assert(output.packets.empty());
    c.path_error(101, EMSGSIZE, 200);
    assert(output.pop().bytes.size() == 160 && c.retained() == sizeof(bytes));
    while (!output.packets.empty())
        assert(output.pop().bytes.size() <= 160);
    c.path_error(101, ECONNREFUSED, 0);
    assert(c.state() == State::established && !c.error());
    c.path_error(101, EMSGSIZE, 67);
    assert(output.packets.empty());
    c.path_error(101, EMSGSIZE, 68);
    assert(output.pop().bytes.size() == 28);
}

void scaled_cache() {
    for (unsigned ceiling : {65535u, 65536u, 262144u, 1048576u, 65535u << 14}) {
        ReceivePolicy policy{65535, ceiling};
        assert(policy.valid());
        assert((65535u << policy.scale()) >= ceiling);
        assert(!policy.scale() || (65535u << (policy.scale() - 1)) < ceiling);
    }
    assert((!ReceivePolicy{65536, 1048576}.valid()));
    assert((!ReceivePolicy{32768, 1000}.valid()));
    assert((!ReceivePolicy{32768, 1u << 30}.valid()));
    SynCache<> cache;
    Output output;
    Tuple tuple{1, 2, 1000, 2000};
    auto peer = incoming(200, 0, syn, 123);
    peer.options.has_scale = true;
    peer.options.scale = 7;
    assert(cache.insert(1, tuple, peer, 100, 0, output, {}, {65535, 1048576}));
    auto synack = output.pop();
    assert(synack.header.window == 65535 && synack.options.scale == 5);
    // Configuration and peer options changing during retry cannot renegotiate.
    peer.options.scale = 2;
    assert(cache.insert(1, tuple, peer, 999, second, output, {}, {32768, 65535}));
    synack = output.pop();
    assert(synack.header.window == 65535 && synack.options.scale == 5);
    auto final = incoming(201, 101, ack, 100);
    auto* entry = cache.acknowledged(tuple, final);
    assert(entry && entry->scale == 7 && entry->receive.ceiling == 1048576);
    ReceiveBudget budget(5 * sizeof(ReceiveChunk));
    ReceivePool pool(budget);
    pool.request(5);
    pool.service();
    pool.collect();
    using LargeReceive = ReceiveBuffer<1048576, PooledReceiveStorage<>>;
    Connection<Output, LargeReceive> c(output, 1, 2, 1000, 2000, entry->iss, second,
                                       entry->receive.initial, &pool, entry->receive.ceiling);
    c.established(entry->syn_segment(), final);
    cache.erase(*entry);
    uint8_t data[1000]{};
    assert(c.append({data, sizeof(data)}) == 1000);
    // The final ACK window is scaled by the original peer offer, not the retry.
    assert(output.pop().bytes.size() == 1000);
}

void orphan_receive_funding() {
    using Receiver = ReceiveBuffer<1048576, PooledReceiveStorage<>>;
    ReceiveBudget budget(8 * sizeof(ReceiveChunk));
    ReceivePool pool(budget);
    pool.request(5);
    pool.service();
    pool.collect();
    for (bool new_payload : {false, true}) {
        Output out;
        Connection<Output, Receiver> c(out, 1, 2, 1000, 2000, 100, 0, 65535, &pool);
        c.established(200, 32768, 1460);
        uint8_t data = 1;
        c.input(incoming(201, 101, ack, 100, {&data, 1}), 1);
        assert(c.consume(1) && pool.borrowed() == 5);
        c.orphan();
        assert(pool.borrowed() == 0);
        c.input(incoming(202, 102), 2);
        c.tick(3);
        assert(c.state() == State::fin_wait_2 && pool.borrowed() == 0);
        c.input(incoming(new_payload ? 202 : 201, 102, ack | fin, 100, {&data, 1}), 4);
        assert(c.state() == (new_payload ? State::closed : State::time_wait));
        assert(pool.borrowed() == 0);
    }
}

void cache_and_lifetime() {
    SynCache<> cache;
    Output output;
    Tuple tuple{1, 2, 1000, 2000};
    auto syn_segment = incoming(200, 0, syn);
    assert(cache.insert(1, tuple, syn_segment, 100, 0, output));
    assert(cache.size() == 1 && output.pop().header.flags == (syn | ack));
    assert(cache.next_deadline() == second);
    assert(cache.insert(1, tuple, syn_segment, 999, 1, output));
    assert(output.packets.empty() && cache.find(tuple)->iss == 100);
    auto other = tuple;
    ++other.peer_port;
    assert(cache.insert(2, other, syn_segment, 102, 1, output));
    assert(cache.size() == 2);
    auto final = incoming(201, 102);
    assert(!cache.acknowledged(tuple, final));
    final.header.acknowledgement = 101;
    auto* e = cache.acknowledged(tuple, final);
    assert(e && e->listener == 1);
    // Failed expansion keeps this exact cache entry available for retry.
    assert(cache.acknowledged(tuple, final) == e);
    Conn c(output, tuple.local, tuple.peer, tuple.local_port, tuple.peer_port, e->iss, 1);
    c.established(e->syn_segment(), final);
    cache.erase(*e);
    assert(!cache.find(tuple) && c.state() == State::established);
    cache.release(2);
    assert(!cache.size() && cache.next_deadline() == UINT64_MAX);
    assert(cache.insert(1, tuple, syn_segment, 200, 0, output));
    output.packets.clear();
    output.blocked = true;
    for (unsigned i = 0; i < 100; ++i)
        cache.tick(second + i, output);
    assert(cache.size() == 1);
    cache.tick(75 * second, output);
    assert(!cache.size());

    output.blocked = false;
    for (unsigned i = 0; i < 256; ++i) {
        other.peer_port = uint16_t(2000 + i);
        assert(cache.insert(1 + i % 2, other, syn_segment, 300 + i, i, output));
    }
    assert(cache.size() == 256 && cache.next_deadline() == second);
    other.peer_port = 2255;
    assert(cache.find(other)->iss == 555);
    cache.tick(second + 256, output);
    assert(cache.next_deadline() == second + 64); // Only one timer quantum was processed.
    cache.release(1);
    assert(cache.size() == 128 && cache.find(other));
    cache.withdraw([](auto) { return false; });
    assert(!cache.size() && cache.next_deadline() == UINT64_MAX);

    Output orphan_output;
    Conn orphan(orphan_output, 1, 2, 1000, 2000, 100, 0);
    orphan.established(200, 32768, 1460);
    orphan.orphan();
    assert(orphan_output.pop().header.flags == (fin | ack));
    orphan.input(incoming(201, 102), 1);
    assert(orphan.state() == State::fin_wait_2);
    orphan.tick(60 * second + 1);
    assert(orphan.state() == State::closed && orphan.error() == ETIMEDOUT);

    Output keep_output;
    Conn keep(keep_output, 1, 2, 1000, 2000, 100, 0);
    keep.established(200, 32768, 1460);
    keep.keepalive(true);
    for (unsigned i = 0; i < 9; ++i) {
        keep.tick((7200 + i * 75) * second);
        assert(keep_output.pop().header.sequence == 100);
    }
    keep.tick((7200 + 9 * 75) * second);
    assert(keep.state() == State::closed && keep.error() == ETIMEDOUT);
}

void simultaneous() {
    Output ao, bo;
    Conn a(ao, 1, 2, 1000, 2000, 100, 0);
    Conn b(bo, 2, 1, 2000, 1000, 200, 0);
    a.active_open();
    b.active_open();
    auto asyn = ao.pop(), bsyn = bo.pop();
    a.input(bsyn.segment(), 1);
    b.input(asyn.segment(), 1);
    assert(a.state() == State::syn_received && b.state() == State::syn_received);
    auto asa = ao.pop(), bsa = bo.pop();
    a.input(bsa.segment(), 2);
    b.input(asa.segment(), 2);
    assert(a.state() == State::established && b.state() == State::established);
    ao.packets.clear();
    bo.packets.clear();
    a.shutdown(1);
    b.shutdown(1);
    auto afin = ao.pop(), bfin = bo.pop();
    a.input(bfin.segment(), 3);
    b.input(afin.segment(), 3);
    assert(a.state() == State::closing && b.state() == State::closing);
    auto aack = ao.pop(), back = bo.pop();
    a.input(back.segment(), 4);
    b.input(aack.segment(), 4);
    assert(a.state() == State::time_wait && b.state() == State::time_wait);
}
}

int main() {
    receive_credit();
    train_credit();
    scaled_receive_credit();
    partial_receive_funding();
    receive_autosizing(false);
    receive_autosizing(true);
    rounded_ack_history();
    buffers();
    ordered_receive_ranges();
    ack_policy();
    recovery();
    handshake();
    loss_and_backpressure();
    retransmit_and_reassembly();
    reset_and_persist();
    simultaneous();
    negotiation();
    selective_ack();
    scaled_cache();
    orphan_receive_funding();
    cache_and_lifetime();
    path_mtu();
    timeout_flight_recovery();
    fin_zero_window_and_nagle();
    puts("network TCP connection tests passed");
}

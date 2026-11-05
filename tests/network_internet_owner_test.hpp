#pragma once
#include "userspace/services/network/internet/owner.hpp"

namespace {
using namespace network::internet;
const Mac our_mac{{2, 0, 0, 0, 0, 1}}, peer_mac{{2, 0, 0, 0, 0, 2}};
constexpr uint32_t ours = 0x0a000001, peer = 0x0a000002;
using Engine = Owner;

Owner::Routes route_table(Attachment identity = {1, 1, 1}, uint32_t address = ours,
                          uint16_t mtu = 1500) {
    Owner::Routes r;
    assert(r.add_interface({identity, address, 24, mtu}));
    assert(r.add_route({identity, address & 0xffffff00, 0, 0, 24}));
    assert(r.add_route({identity, 0, (address & 0xffffff00) | 2, 0, 0}));
    r.seal();
    return r;
}

void learn_peer(Owner& owner, uint32_t address = peer, uint32_t local = ours, bool passive = false) {
    uint8_t bytes[60]{};
    memcpy(bytes, our_mac.bytes, 6);
    memcpy(bytes + 6, peer_mac.bytes, 6);
    write16(bytes + 12, 0x0806);
    auto* a = bytes + 14;
    write16(a, 1);
    write16(a + 2, 0x0800);
    a[4] = 6;
    a[5] = 4;
    write16(a + 6, 1);
    memcpy(a + 8, peer_mac.bytes, 6);
    write32(a + 14, address);
    write32(a + 24, local);
    owner.receive({bytes, sizeof(bytes)}, passive);
    assert(bool(owner.output()) == !passive);
    if (!passive) {
        assert(read32(owner.output()->bytes + 28) == local);
        owner.output_done();
    }
}

size_t incoming(uint8_t* bytes, Bytes payload, uint8_t protocol = 1, uint16_t flags = 0,
                uint16_t id = 42, uint32_t source = peer, uint32_t destination = ours,
                Bytes options = {}) {
    const size_t header = 20 + options.size;
    memcpy(bytes, our_mac.bytes, 6);
    memcpy(bytes + 6, peer_mac.bytes, 6);
    write16(bytes + 12, 0x0800);
    auto* p = bytes + 14;
    memset(p, 0, header);
    p[0] = uint8_t(0x40 + header / 4);
    write16(p + 2, uint16_t(header + payload.size));
    write16(p + 4, id);
    write16(p + 6, flags);
    p[8] = 64;
    p[9] = protocol;
    write32(p + 12, source);
    write32(p + 16, destination);
    if (options.size)
        memcpy(p + 20, options.data, options.size);
    write16(p + 10, checksum({p, header}));
    memcpy(p + header, payload.data, payload.size);
    return 14 + header + payload.size;
}

void icmp_sum(uint8_t* p, size_t n) {
    write16(p + 2, 0);
    write16(p + 2, checksum({p, n}));
}

void secondary_owners() {
    const Attachment link{1, 1, 1};
    constexpr uint32_t alias = 0xc0a80101, remote = 0xc0a80102;
    auto routes = route_table();
    // Construct an independently sealed replacement, never mutate a published
    // table. The primary and secondary deliberately use different subnets.
    Owner::Routes multi;
    assert(multi.add_interface({link, ours, 24, 1500}));
    assert(multi.add_interface({link, alias, 24, 1500}));
    assert(multi.add_route({link, 0x0a000000, 0, 0, 24}));
    assert(multi.add_route({link, 0xc0a80100, 0, 0, 24}));
    multi.seal();
    static Owner owner({link, ours, 24, 1500}, our_mac, multi);
    uint8_t echo[16]{};
    echo[0] = 8;
    icmp_sum(echo, sizeof(echo));
    // ARP request source must be on the secondary subnet, not the primary.
    assert(owner.send(remote, 1, {echo, sizeof(echo)}, true) == Owner::Send::accepted);
    owner.tick(1);
    auto* frame = owner.output();
    assert(frame && read16(frame->bytes + 12) == 0x0806);
    assert(read32(frame->bytes + 28) == alias && read32(frame->bytes + 38) == remote);
    owner.output_done();
    learn_peer(owner, remote, alias);
    owner.tick(2);
    frame = owner.output();
    IPv4 ip;
    assert(frame && ipv4({frame->bytes + 14, frame->size - 14}, ip) == Decode::okay);
    assert(ip.source == alias && ip.destination == remote);
    owner.output_done();
    // A bound primary may use this link's secondary subnet as its next hop.
    assert(owner.send(remote, 1, {echo, sizeof(echo)}, true, {}, ours) == Owner::Send::accepted);
    owner.tick(3);
    frame = owner.output();
    assert(frame && read32(frame->bytes + 26) == ours);
    owner.output_done();
    uint8_t bytes[128]{};
    const auto size = incoming(bytes, {echo, sizeof(echo)}, 1, 0, 42, remote, alias);
    owner.receive({bytes, size});
    owner.tick(4);
    frame = owner.output();
    assert(frame && ipv4({frame->bytes + 14, frame->size - 14}, ip) == Decode::okay);
    assert(ip.source == alias && ip.destination == remote && ip.payload.data[0] == 0);
    owner.output_done();
    // Removing the secondary in a replacement owner prevents both ingress and
    // explicit source use; replacement publication/TX fencing belongs to N8.
    static Owner removed({link, ours, 24, 1500}, our_mac, routes);
    removed.receive({bytes, size});
    assert(removed.stats.filtered == 1 && !removed.output());
    assert(removed.send(peer, 1, {echo, sizeof(echo)}, true, {}, alias) == Owner::Send::no_route);
    owner.shutdown();
    removed.shutdown();
}

void owners() {
    // Static storage avoids exhausting the native init thread's stack. Placement
    // is private and every fixture drains/shuts down before constructing another.
    static Owner engine({{1, 1, 1}, ours, 24, 1500}, our_mac, route_table());
    uint8_t echo[32]{};
    echo[0] = 8;
    write16(echo + 4, 123);
    icmp_sum(echo, sizeof(echo));
    assert(engine.send(peer, 1, {echo, sizeof(echo)}) == Owner::Send::accepted);
    engine.tick(1);
    assert(engine.output() && read16(engine.output()->bytes + 12) == 0x0806);
    engine.output_done();
    learn_peer(engine);
    engine.tick(2);
    assert(engine.output() && read16(engine.output()->bytes + 12) == 0x0800);
    engine.output_done();
    uint8_t frame[9000]{};
    auto size = incoming(frame, {echo, sizeof(echo)});
    engine.receive({frame, size});
    engine.tick(3);
    assert(engine.stats.echo_requests == 1 && engine.output());
    Ethernet eth;
    IPv4 ip;
    assert(ethernet({engine.output()->bytes, engine.output()->size}, eth) == Decode::okay);
    assert(ipv4(eth.payload, ip) == Decode::okay && ip.payload.data[0] == 0 &&
           !checksum(ip.payload));
    engine.output_done();
    // Loopback must never resolve ARP or publish a physical frame.
    assert(engine.send(0x7f000002, 1, {echo, sizeof(echo)}) == Owner::Send::accepted);
    engine.tick(4);
    engine.tick(5);
    assert(engine.stats.echo_replies == 1 && !engine.output());
    // Unknown upper protocol -> protocol unreachable with original quote.
    size = incoming(frame, {echo, sizeof(echo)}, 99);
    engine.receive({frame, size});
    engine.tick(6);
    assert(engine.output());
    assert(ethernet({engine.output()->bytes, engine.output()->size}, eth) == Decode::okay);
    assert(ipv4(eth.payload, ip) == Decode::okay && ip.payload.data[0] == 3 &&
           ip.payload.data[1] == 2);
    assert(!memcmp(ip.payload.data + 8, frame + 14, 28));
    engine.output_done();
    // Strong host, L2 broadcast, loopback-source and bad checksum suppression.
    const auto before = engine.stats.errors_sent;
    size = incoming(frame, {echo, sizeof(echo)}, 99, 0, 42, peer, ours + 10);
    engine.receive({frame, size});
    size = incoming(frame, {echo, sizeof(echo)}, 99, 0, 42, 0x7f000001);
    engine.receive({frame, size});
    size = incoming(frame, {echo, sizeof(echo)}, 99);
    memset(frame, 255, 6);
    engine.receive({frame, size});
    engine.tick(7);
    assert(engine.stats.errors_sent == before && !engine.output());
    // Semantic RR pointer error returns parameter problem. Unknown options ignore.
    uint8_t bad_option[]{7, 7, 3, 0, 0, 0, 0, 0};
    size = incoming(frame, {echo, sizeof(echo)}, 1, 0, 42, peer, ours, {bad_option, 8});
    engine.receive({frame, size});
    engine.tick(8);
    assert(engine.output());
    assert(ethernet({engine.output()->bytes, engine.output()->size}, eth) == Decode::okay);
    assert(ipv4(eth.payload, ip) == Decode::okay && ip.payload.data[0] == 12);
    engine.output_done();
    bad_option[2] = 4;
    size = incoming(frame, {echo, sizeof(echo)}, 1, 0, 42, peer, ours, {bad_option, 8});
    engine.receive({frame, size});
    engine.tick(9);
    assert(engine.output());
    assert(ethernet({engine.output()->bytes, engine.output()->size}, eth) == Decode::okay);
    assert(ipv4(eth.payload, ip) == Decode::okay && ip.options.data[2] == 8 &&
           read32(ip.options.data + 3) == ours);
    engine.output_done();

    // Reversed fragments reconstruct one echo; overlap poisons the entire key.
    size = incoming(frame, {echo + 16, 16}, 1, 2, 71);
    engine.receive({frame, size});
    size = incoming(frame, {echo, 16}, 1, 0x2000, 71);
    engine.receive({frame, size});
    engine.tick(10);
    assert(engine.stats.fragment_complete == 1 && engine.output());
    engine.output_done();
    size = incoming(frame, {echo, 16}, 1, 0x2000, 72);
    engine.receive({frame, size});
    engine.receive({frame, size});
    size = incoming(frame, {echo + 16, 16}, 1, 2, 72);
    engine.receive({frame, size});
    engine.tick(11);
    assert(engine.stats.fragment_complete == 1 && !engine.output());
    size = incoming(frame, {echo, 16}, 1, 0x2000, 73);
    engine.receive({frame, size});
    engine.tick(30000000012ull); // Missing fragment generates time-exceeded, code 1.
    assert(engine.fragment_count() == 0 && engine.output());
    assert(ethernet({engine.output()->bytes, engine.output()->size}, eth) == Decode::okay);
    assert(ipv4(eth.payload, ip) == Decode::okay && ip.payload.data[0] == 11 &&
           ip.payload.data[1] == 1);
    engine.output_done();
    // ICMP error validation and correlated-to-recent-output PMTU update.
    uint8_t large[1000]{};
    large[0] = 8;
    icmp_sum(large, sizeof(large));
    assert(engine.send(peer, 1, {large, sizeof(large)}, true) == Owner::Send::accepted);
    engine.tick(30000000013ull);
    const auto* transmitted = engine.output();
    assert(transmitted);
    uint8_t error[36]{};
    error[0] = 3;
    error[1] = 4;
    write16(error + 6, 576);
    memcpy(error + 8, transmitted->bytes + 14, 28);
    engine.output_done();
    icmp_sum(error, sizeof(error));
    size = incoming(frame, {error, sizeof(error)});
    frame[14 + 20 + 8 + 12] ^= 1; // forged quote must not alter PMTU
    icmp_sum(frame + 34, sizeof(error));
    engine.receive({frame, size});
    assert(engine.mtu(peer) == 1500);
    size = incoming(frame, {error, sizeof(error)});
    engine.receive({frame, size});
    assert(engine.mtu(peer) == 576 && engine.stats.errors_received == 1);
    Owner::Error event;
    assert(engine.take_error(event) && event.mtu == 576);
    assert(engine.send(peer, 1, {large, sizeof(large)}, true) == Owner::Send::too_large);
    assert(engine.send(peer, 1, {large, sizeof(large)}, false) == Owner::Send::accepted);
    engine.tick(30000000014ull);
    unsigned fragments = 0;
    size_t recovered = 0;
    while (engine.output()) {
        assert(ethernet({engine.output()->bytes, engine.output()->size}, eth) == Decode::okay);
        assert(ipv4(eth.payload, ip) == Decode::okay && ip.header.size + ip.payload.size <= 576);
        assert(ip.fragment_offset == recovered);
        recovered += ip.payload.size;
        ++fragments;
        engine.output_done();
    }
    assert(fragments == 2 && recovered == sizeof(large));
    engine.shutdown();
    assert(engine.send(peer, 1, {echo, 32}) == Owner::Send::closed);
    assert(!engine.pending_count() && !engine.fragment_count() && !engine.output());
}

void isolation_and_limits() {
    static Owner a({{1, 1, 11}, ours, 24, 68}, our_mac, route_table({1, 1, 11}, ours, 68));
    static Owner b({{1, 2, 12}, ours + 256, 24, 1500}, our_mac,
                   route_table({1, 2, 12}, ours + 256));
    static uint8_t message[8000]{};
    message[0] = 8;
    icmp_sum(message, sizeof(message));
    assert(a.send(peer, 1, {message, sizeof(message)}) == Owner::Send::accepted);
    assert(b.send(peer + 256, 1, {message, 16}) == Owner::Send::accepted);
    a.tick(1);
    b.tick(1);
    assert(a.output() && b.output());
    a.output_done();
    b.output_done();
    learn_peer(a);
    a.tick(2);
    b.tick(2);
    assert(a.output() && !b.output() && b.pending_count() == 1);
    size_t count = 0, total = 0;
    while (a.output()) {
        Ethernet eth;
        IPv4 ip;
        assert(ethernet({a.output()->bytes, a.output()->size}, eth) == Decode::okay);
        assert(ipv4(eth.payload, ip) == Decode::okay && ip.header.size + ip.payload.size <= 68);
        assert(ip.fragment_offset == total);
        total += ip.payload.size;
        ++count;
        a.output_done();
    }
    assert(count > 128 && total == sizeof(message));
    // Same address spoofed on another ingress does not resolve that NIC's ARP.
    uint8_t request[80]{};
    auto size = incoming(request, {message, 16}, 1, 0, 4, peer, ours);
    const auto received = b.stats.echo_requests;
    b.receive({request, size});
    b.tick(3);
    assert(b.stats.echo_requests == received && b.pending_count() == 1);
    // Bad source routes fail with code 5, never enable forwarding.
    learn_peer(a);
    const uint8_t source_route[]{131, 7, 4, 10, 0, 0, 3, 0};
    size = incoming(request, {message, 16}, 99, 0, 4, peer, ours, {source_route, 8});
    a.receive({request, size});
    a.tick(4);
    assert(a.output());
    Ethernet eth;
    IPv4 ip;
    assert(ethernet({a.output()->bytes, a.output()->size}, eth) == Decode::okay);
    assert(ipv4(eth.payload, ip) == Decode::okay && ip.payload.data[0] == 3 &&
           ip.payload.data[1] == 5);
    while (a.output())
        a.output_done();
    // Flood responses are bounded independently of pending/output capacity.
    for (unsigned i = 0; i < 1000; ++i)
        a.receive({request, size});
    a.tick(5);
    assert(a.pending_count() <= 16);
    count = 0;
    while (a.output()) {
        ++count;
        a.output_done();
    }
    assert(count <= 64);
    a.shutdown();
    b.shutdown();
}

void bounded_states() {
    DatagramIds identifiers;
    uint16_t id = 777;
    for (unsigned i = 0; i != 65536; ++i) {
        assert(identifiers.acquire(i, id) && id == i);
    }
    assert(!identifiers.acquire(65536, id));
    assert(!identifiers.acquire(DatagramIds::lifetime * 2, id)); // Time alone is insufficient.
    identifiers.quiescent(65536);
    identifiers.quiescent(70000); // Repeated idle observations retain the first fence.
    assert(!identifiers.acquire(DatagramIds::lifetime, id));
    assert(identifiers.acquire(DatagramIds::lifetime + 65536, id) && id == 0);

    // Partition every 16-bit identifier exactly once, including non-power-of-
    // two device queue counts. No owner may reuse early or change its partition
    // once it has issued IDs. Exhaustion remains backpressure until quiet time.
    const unsigned partition_counts[]{1, 3, 4, 16};
    for (unsigned count : partition_counts) {
        static bool seen[65536];
        for (auto& value : seen) value = false;
        for (unsigned owner = 0; owner < count; ++owner) {
            DatagramIds shard;
            assert(shard.partition(owner, count));
            unsigned used = 0;
            while (shard.acquire(1, id)) {
                assert(!seen[id] && id % count == owner);
                seen[id] = true; ++used;
            }
            assert(used && !shard.partition(0, 1));
            shard.quiescent(10);
            assert(!shard.acquire(DatagramIds::lifetime + 9, id));
            assert(shard.acquire(DatagramIds::lifetime + 10, id) && id == owner);
        }
        for (bool value : seen) assert(value);
    }
    DatagramIds invalid_partition;
    assert(!invalid_partition.partition(0, 0) && !invalid_partition.partition(16, 16) &&
           !invalid_partition.partition(0, 17));
    static Owner passive({{1, 3, 3}, ours, 24, 1500}, our_mac, route_table({1, 3, 3}));
    learn_peer(passive, peer, ours, true);
    assert(!passive.stats.arp_replies);
    const uint8_t payload[8]{};
    assert(passive.send(peer, 17, {payload, sizeof(payload)}) == Owner::Send::accepted);
    passive.tick(1);
    assert(passive.output() && read16(passive.output()->bytes + 12) == 0x0800);
    passive.shutdown();

    static Owner flood({{1, 2, 2}, ours, 24, 1500}, our_mac, route_table({1, 2, 2}));
    uint8_t echo[16]{8};
    icmp_sum(echo, sizeof(echo));
    for (unsigned i = 0; i < 16; ++i)
        assert(flood.send(0x0a000010 + i, 1, {echo, 16}) == Owner::Send::accepted);
    assert(flood.send(peer, 1, {echo, 16}) == Owner::Send::full);
    flood.tick(1);
    while (flood.output())
        flood.output_done();
    flood.tick(1000000001);
    flood.tick(2000000001);
    flood.tick(3000000001);
    assert(!flood.pending_count() && flood.stats.neighbor_failed == 16);
    while (flood.output())
        flood.output_done();
    // Reassembly capacity, deadline, late data and attachment isolation.
    static Reassembly<2> reassembly;
    uint8_t bytes[80]{};
    IPv4 ip;
    size_t out_size = 999;
    static uint8_t out[8192];
    incoming(bytes, {echo, 8}, 1, 0x2000, 1);
    assert(ipv4({bytes + 14, 28}, ip) == Decode::okay);
    assert(reassembly.insert({1, 1, 1}, ip, 0, out, sizeof(out), out_size) ==
           Reassembly<2>::Result::pending);
    assert(reassembly.insert({1, 2, 1}, ip, 0, out, sizeof(out), out_size) ==
           Reassembly<2>::Result::pending);
    assert(reassembly.insert({1, 1, 2}, ip, 0, out, sizeof(out), out_size) ==
           Reassembly<2>::Result::full);
    assert(out_size == 999);
    unsigned expired = 0;
    reassembly.tick(Reassembly<2>::lifetime, [&](Attachment, Bytes, Bytes) { ++expired; });
    assert(expired == 2 && !reassembly.live());
    // ECN survives reassembly; mixing Not-ECT with CE cannot launder marking.
    incoming(bytes, {echo, 8}, 1, 0x2000, 2);
    bytes[15] = 2;
    write16(bytes + 24, 0);
    write16(bytes + 24, checksum({bytes + 14, 20}));
    assert(ipv4({bytes + 14, 28}, ip) == Decode::okay);
    assert(reassembly.insert({1, 1, 1}, ip, Reassembly<2>::lifetime, out, sizeof(out), out_size) ==
           Reassembly<2>::Result::pending);
    incoming(bytes, {echo + 8, 8}, 1, 1, 2);
    bytes[15] = 3;
    write16(bytes + 24, 0);
    write16(bytes + 24, checksum({bytes + 14, 20}));
    assert(ipv4({bytes + 14, 28}, ip) == Decode::okay);
    assert(reassembly.insert({1, 1, 1}, ip, Reassembly<2>::lifetime, out, sizeof(out), out_size) ==
           Reassembly<2>::Result::complete);
    assert((out[1] & 3) == 3);
    incoming(bytes, {echo, 8}, 1, 0x2000, 3);
    assert(ipv4({bytes + 14, 28}, ip) == Decode::okay);
    assert(reassembly.insert({1, 1, 1}, ip, Reassembly<2>::lifetime, out, sizeof(out), out_size) ==
           Reassembly<2>::Result::pending);
    incoming(bytes, {echo + 8, 8}, 1, 1, 3);
    bytes[15] = 3;
    write16(bytes + 24, 0);
    write16(bytes + 24, checksum({bytes + 14, 20}));
    assert(ipv4({bytes + 14, 28}, ip) == Decode::okay);
    assert(reassembly.insert({1, 1, 1}, ip, Reassembly<2>::lifetime, out, sizeof(out), out_size) ==
           Reassembly<2>::Result::rejected);
    reassembly.clear();
    // Bounded deterministic input noise and state reset, no callback/DMA aliases.
    uint8_t frame[128]{};
    uint32_t random = 98765;
    for (unsigned run = 0; run < 10000; ++run) {
        for (auto& byte : frame) {
            random = random * 1664525 + 1013904223;
            byte = uint8_t(random >> 24);
        }
        flood.receive({frame, run % 129});
    }
    flood.shutdown();
}
}

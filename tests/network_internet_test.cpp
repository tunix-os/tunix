// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/internet/wire.hpp"
#include "userspace/services/network/internet/routes.hpp"
#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
#include "network_internet_owner_test.hpp"

using namespace network::internet;

static void fix_checksum(uint8_t* packet) {
    write16(packet + 10, 0);
    write16(packet + 10, checksum({packet, size_t(packet[0] & 15) * 4}));
}

static void checksums() {
    // RFC 1071 example; independent byte-at-a-time oracle covers chunk boundaries.
    const uint8_t example[]{0, 1, 0xf2, 3, 0xf4, 0xf5, 0xf6, 0xf7};
    assert(checksum({example, sizeof(example)}) == 0x220d);
    static uint8_t bytes[65539];
    for (size_t i = 0; i < sizeof(bytes); ++i)
        bytes[i] = uint8_t(i * 71 + 13);
    const size_t sizes[]{0, 1, 2, 32769, sizeof(bytes)};
    for (size_t size : sizes) {
        uint64_t oracle = 0;
        for (size_t i = 0; i < size; ++i)
            oracle += uint64_t(bytes[i]) << ((i & 1) ? 0 : 8);
        while (oracle >> 16)
            oracle = (oracle & 65535) + (oracle >> 16);
        const auto expected = uint16_t(~oracle);
        assert(checksum({bytes, size}) == expected);
        for (size_t split = 0; split <= size; split += size > 100 ? 127 : 1) {
            Checksum sum;
            sum.add({bytes, split});
            sum.add({nullptr, 0});
            sum.add({bytes + split, size - split});
            assert(sum.value() == expected);
        }
        Checksum sum;
        for (size_t i = 0; i < size; ++i)
            sum.add({bytes + i, 1});
        assert(sum.value() == expected);
    }
}

// Put the last readable byte against PROT_NONE. Misaligned starts and odd
// segmentation exercise the exact same extent contract as private packet views.
static void checksum_bounds() {
    const auto page = size_t(sysconf(_SC_PAGESIZE));
    auto* memory = static_cast<uint8_t*>(
        mmap(nullptr, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(memory != MAP_FAILED);
    assert(!mprotect(memory + page, page, PROT_NONE));
    for (size_t i = 0; i < page; ++i)
        memory[i] = uint8_t(i * 73 + 9);
    for (size_t size = 0; size <= page; ++size) {
        const auto* begin = memory + page - size;
        uint64_t oracle = 0;
        for (size_t i = 0; i < size; ++i)
            oracle += uint64_t(begin[i]) << ((i & 1) ? 0 : 8);
        while (oracle >> 16)
            oracle = (oracle & 65535) + (oracle >> 16);
        assert(checksum({begin, size}) == uint16_t(~oracle));
        if (size) {
            Checksum split;
            split.add({begin, 1});
            split.add({begin + 1, size - 1});
            assert(split.value() == uint16_t(~oracle));
        }
    }
    assert(!munmap(memory, page * 2));
}

static void wire() {
    uint8_t bytes[80]{};
    IPv4 ip;
    ip.source = 123;
    for (size_t size = 0; size < 20; ++size)
        assert(ipv4({bytes, size}, ip) == Decode::truncated);
    assert(ip.source == 123);
    bytes[0] = 0x45;
    bytes[8] = 64;
    bytes[9] = 1;
    write16(bytes + 2, 28);
    write32(bytes + 12, 0x0a000001);
    write32(bytes + 16, 0x0a000002);
    fix_checksum(bytes);
    assert(ipv4({bytes, sizeof(bytes)}, ip) == Decode::okay);
    assert(ip.source == 0x0a000001 && ip.payload.size == 8 && ip.header.size == 20);
    assert(ipv4({bytes, 27}, ip) == Decode::truncated);
    bytes[8] ^= 1;
    assert(ipv4({bytes, sizeof(bytes)}, ip) == Decode::checksum);
    bytes[8] ^= 1;
    write16(bytes + 6, 0x2000);
    fix_checksum(bytes);
    assert(ipv4({bytes, sizeof(bytes)}, ip) == Decode::okay && ip.more_fragments);
    write16(bytes + 2, 27);
    fix_checksum(bytes);
    assert(ipv4({bytes, sizeof(bytes)}, ip) == Decode::fragment);
    write16(bytes + 2, 28);
    write16(bytes + 6, 0x1fff);
    fix_checksum(bytes);
    assert(ipv4({bytes, sizeof(bytes)}, ip) == Decode::fragment);
    write16(bytes + 6, 0x6000);
    fix_checksum(bytes);
    assert(ipv4({bytes, sizeof(bytes)}, ip) == Decode::fragment);
    write16(bytes + 6, 0);
    bytes[0] = 0x46;
    bytes[20] = 131;
    bytes[21] = 3;
    bytes[22] = 4;
    fix_checksum(bytes);
    assert(ipv4({bytes, sizeof(bytes)}, ip) == Decode::okay && ip.source_route);
    bytes[21] = 5;
    fix_checksum(bytes);
    assert(ipv4({bytes, sizeof(bytes)}, ip) == Decode::option);
    bytes[20] = 0;
    bytes[21] = 0;
    bytes[22] = 0;
    bytes[23] = 1;
    fix_checksum(bytes);
    assert(ipv4({bytes, sizeof(bytes)}, ip) == Decode::option);
    bytes[20] = 7;
    bytes[21] = 4;
    bytes[23] = 0;
    write16(bytes + 6, 1);
    fix_checksum(bytes);
    assert(ipv4({bytes, sizeof(bytes)}, ip) == Decode::option);

    uint8_t frame[64]{};
    frame[6] = 2;
    frame[11] = 1;
    write16(frame + 12, 0x0806);
    auto* a = frame + 14;
    write16(a, 1);
    write16(a + 2, 0x0800);
    a[4] = 6;
    a[5] = 4;
    write16(a + 6, 1);
    memcpy(a + 8, frame + 6, 6);
    write32(a + 24, 0x0a000001);
    Ethernet eth;
    Arp request;
    for (size_t size = 0; size < 14; ++size)
        assert(ethernet({frame, size}, eth) == Decode::truncated);
    assert(ethernet({frame, sizeof(frame)}, eth) == Decode::okay);
    assert(arp(eth, request) == Decode::okay && request.sender_ip == 0);
    for (size_t size = 0; size < 28; ++size) {
        eth.payload.size = size;
        assert(arp(eth, request) == Decode::truncated);
    }
    eth.payload.size = 50;
    a[8] = 4;
    assert(arp(eth, request) == Decode::malformed);
    write16(frame + 12, 0x8100);
    assert(ethernet({frame, sizeof(frame)}, eth) == Decode::unsupported);

    // Deterministic hostile byte corpus with bounded borrowed views, under ASan/UBSan.
    uint32_t state = 12345;
    for (unsigned run = 0; run < 10000; ++run) {
        for (auto& byte : bytes) {
            state = state * 1664525 + 1013904223;
            byte = uint8_t(state >> 24);
        }
        if (run & 1) {
            bytes[0] = uint8_t(0x45 + run % 11);
            fix_checksum(bytes);
        }
        const auto length = size_t(run % (sizeof(bytes) + 1));
        (void)ipv4({bytes, length}, ip);
        if (ethernet({bytes, length}, eth) == Decode::okay)
            (void)arp(eth, request);
    }
}

static void routes() {
    const Attachment one{1, 1, 1}, two{1, 2, 2}, other{2, 1, 1};
    RouteSnapshot table;
    assert(table.add_interface({one, 0x0a000001, 24, 1500}));
    assert(table.add_interface({two, 0xc0a80101, 24, 1400}));
    assert(table.add_interface({other, 0x0a000001, 24, 1500}));
    assert(!table.add_interface({{1, 1, 2}, 0x0a010001, 24, 1500}));
    assert(table.add_route({one, 0x0a000000, 0, 0, 24}));
    assert(table.add_route({two, 0, 0xc0a80102, 20, 0}));
    assert(table.add_route({one, 0, 0x0a000002, 10, 0}));
    assert(table.add_route({other, 0, 0x0a000003, 0, 0}));
    assert(!table.add_route({{1, 1, 2}, 0, 0x0a000002, 0, 0}));
    assert(!table.add_route({one, 0, 0xc0a80102, 0, 0}));
    assert(!table.add_route({one, 0, 0, 0, 0}));
    SelectedRoute selected;
    assert(!table.select(1, 0x08080808, 0, selected));
    table.seal();
    assert(!table.add_route({one, 0x0a000002, 0, 0, 32}));
    assert(table.select(1, 0x08080808, 0, selected) && selected.attachment == one);
    assert(table.select(1, 0x08080808, 0, selected, &two) && selected.attachment == two &&
           selected.source == 0xc0a80101);
    const auto kept = selected;
    const Attachment stale{two.domain, two.interface, two.generation + 1};
    assert(!table.select(1, 0x08080808, 0, selected, &stale) &&
           selected.attachment == kept.attachment);
    assert(!table.select(1, 0x08080808, 0x0a000001, selected, &two));
    assert(!table.local(1, 0x0a000001, 0, selected, &two));
    assert(table.select(1, 0x08080808, 0xc0a80101, selected) && selected.attachment == two);
    assert(table.select(1, 0x0a000005, 0, selected) && selected.next_hop == 0x0a000005);
    assert(table.select(2, 0x08080808, 0, selected) && selected.next_hop == 0x0a000003);
    assert(!table.select(1, 0x0a0000ff, 0, selected));
    assert(!table.select(1, 0x0a000000, 0, selected));
    assert(table.local(1, 0xc0a80101, 0, selected) && selected.attachment == two);
    assert(table.local(1, 0x7f000002, 0, selected) && selected.source == 0x7f000001);
    assert(!table.local(1, 0x7f000002, 0xc0a80101, selected));
    assert(!table.local(2, 0xc0a80101, 0, selected));
    assert(!table.select(3, 0x08080808, 0, selected));
    assert(!table.select(1, 0x7f000001, 0, selected));
    assert(!table.select(1, 0xe0000001, 0, selected));
    assert(!table.select(1, 0x08080808, 0x0a000099, selected));

    // Equal routes produce the same choice independent of insertion order.
    for (unsigned reverse = 0; reverse != 2; ++reverse) {
        RouteSnapshot equal;
        assert(equal.add_interface({one, 0x0a000001, 24, 1500}));
        assert(equal.add_interface({two, 0xc0a80101, 24, 1500}));
        const Route candidates[]{{one, 0, 0x0a000002, 0, 0}, {two, 0, 0xc0a80102, 0, 0}};
        assert(equal.add_route(candidates[reverse]));
        assert(equal.add_route(candidates[1 - reverse]));
        equal.seal();
        assert(equal.select(1, 0x08080808, 0, selected) && selected.attachment == one);
    }
    RouteSnapshot point;
    assert(point.add_interface({one, 0x0a000000, 31, 68}));
    assert(point.add_route({one, 0x0a000000, 0, 0, 31}));
    point.seal();
    assert(point.select(1, 0x0a000001, 0, selected));
}

static void secondary_routes() {
    const Attachment link{1, 1, 1}, other{1, 2, 2};
    RouteSnapshot routes;
    assert(routes.add_interface({link, 0x0a000001, 24, 1500}));
    assert(routes.add_interface({link, 0xc0a80101, 24, 1500}));
    assert(routes.add_interface({link, 0xc0a80103, 24, 1500}));
    assert(routes.add_interface({other, 0xac100001, 16, 1500}));
    assert(!routes.add_interface({other, 0xc0a80103, 24, 1500}));
    assert(!routes.add_interface({{1, 1, 2}, 0xc0a80104, 24, 1500}));
    assert(!routes.add_interface({link, 0xc0a80104, 24, 1400}));
    assert(routes.add_route({link, 0xc0a80100, 0, 0, 24}));
    assert(routes.add_route({link, 0x0a000000, 0, 0, 24}));
    assert(routes.add_route({link, 0, 0xc0a80102, 0, 0}));
    assert(!routes.add_route({link, 0, 0xc0a80103, 0, 0}));
    assert(!routes.add_route({link, 0, 0xac100002, 0, 0}));
    routes.seal();
    SelectedRoute selected{};
    assert(routes.select(1, 0xc0a80109, 0, selected) && selected.source == 0xc0a80101);
    assert(routes.select(1, 0x08080808, 0, selected) && selected.source == 0xc0a80101);
    assert(routes.select(1, 0xc0a80109, 0x0a000001, selected) && selected.source == 0x0a000001);
    assert(routes.select(1, 0xc0a80109, 0xc0a80103, selected) && selected.source == 0xc0a80103);
    assert(!routes.select(1, 0xc0a80109, 0xac100001, selected));
    assert(routes.local(1, 0xc0a80103, 0x0a000001, selected) && selected.source == 0x0a000001);
    assert(!routes.local(1, 0xc0a80103, 0xac100001, selected));
    assert(!routes.select(1, 0xc0a801ff, 0, selected));
    assert(!routes.valid_peer(link, 0xc0a80103));
    assert(!routes.valid_peer(link, 0xc0a801ff));
    assert(routes.valid_peer(link, 0x08080808));
    assert(routes.reachable(link, 0xc0a80102));
    assert(!routes.reachable(other, 0xc0a80102));
    RouteSnapshot overlapping;
    assert(overlapping.add_interface({link, 0xc0a80101, 24, 1500}));
    assert(overlapping.add_interface({link, 0xc0a80181, 25, 1500}));
    assert(overlapping.add_route({link, 0xc0a80100, 0, 0, 24}));
    assert(!overlapping.add_route({link, 0, 0xc0a80180, 0, 0}));
    overlapping.seal();
    assert(overlapping.select(1, 0xc0a80190, 0, selected) && selected.source == 0xc0a80181);
    assert(overlapping.select(1, 0xc0a80190, 0xc0a80101, selected) &&
           selected.source == 0xc0a80101);
    assert(!overlapping.valid_peer(link, 0xc0a80180));
    // A snapshot can grow past one management page without invalidating a sealed reader.
    RouteSnapshot full;
    for (unsigned i = 1; i <= 128; ++i)
        assert(full.add_interface({link, 0x0a000000 + i, 24, 1500}));
    full.seal();
    auto published = full;
    full = {};
    assert(published.owns(link, 0x0a000080) && !published.owns(link, 0x0a000081));
    assert(!published.add_interface({link, 0x0a000081, 24, 1500}));
}

extern "C" int tunix_network_internet_test() {
    checksums();
    checksum_bounds();
    wire();
    routes();
    secondary_routes();
    secondary_owners();
    owners();
    bounded_states();
    output_growth();
    path_mtu_growth();
    quote_history_pressure();
    isolation_and_limits();
    puts("network internet primitives: passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_internet_test();
}
#endif

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/tcp/wire.hpp"
#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>

namespace {
using namespace network;
constexpr uint32_t source = 0x0a000001, destination = 0x0a000002;

// Independent pseudoheader oracle: integer accumulation, no production checksum
// accumulator, byte readers or packet encoder are used to qualify the checksum.
uint16_t oracle(const uint8_t* bytes, size_t size) {
    uint32_t sum =
        (source >> 16) + (source & 65535) + (destination >> 16) + (destination & 65535) + 6 + size;
    for (size_t i = 0; i < size; ++i)
        sum += uint32_t(bytes[i]) << (i % 2 ? 0 : 8);
    while (sum >> 16)
        sum = (sum & 65535) + (sum >> 16);
    return uint16_t(~sum);
}

void seal(uint8_t* bytes, size_t size) {
    bytes[16] = bytes[17] = 0;
    const auto sum = oracle(bytes, size);
    bytes[16] = uint8_t(sum >> 8);
    bytes[17] = uint8_t(sum);
}

internet::IPv4 input(const uint8_t* bytes, size_t size) {
    internet::IPv4 ip;
    ip.source = source;
    ip.destination = destination;
    ip.protocol = 6;
    ip.payload = {bytes, size};
    return ip;
}

void sequences() {
    static_assert(tcp::before(0xfffffff0, 8) && tcp::after(8, 0xfffffff0));
    static_assert(!tcp::before(0, tcp::half_space) && !tcp::before(tcp::half_space, 0));
    static_assert(tcp::between(0, 0xfffffff0, 16) && !tcp::between(17, 0xfffffff0, 16));
    static_assert(tcp::in_window(0, 0xffffffff, 2) && !tcp::in_window(1, 0xffffffff, 2));
    static_assert(!tcp::in_window(0, 0, 0) && !tcp::in_window(0, 0, tcp::half_space));
    uint32_t random = 17;
    for (unsigned i = 0; i < 50000; ++i) {
        random = random * 1664525 + 1013904223;
        const auto base = random;
        random = random * 1664525 + 1013904223;
        const uint32_t distance = 1 + random % (tcp::half_space - 1);
        const uint32_t end = base + distance;
        assert(tcp::before(base, end) && !tcp::before(end, base));
        assert(tcp::between(base + distance / 2, base, end));
        assert(!tcp::between(base - 1, base, end) && !tcp::between(end + 1, base, end));
        assert(tcp::before_equal(base, base) && tcp::after_equal(base, base));
    }
}

void wire() {
    // Independently laid-out SYN: source 1234, destination 80, wrapping sequence,
    // MSS, scale above the negotiated limit, SACK permitted and timestamps.
    uint8_t packet[64]{0x04, 0xd2, 0,  80, 0xff, 0xff, 0xff, 0xff, 0,    0,    0, 0, 0xa0, 2,
                       0x80, 0,    0,  0,  0,    0,    2,    4,    0x05, 0xb4, 3, 3, 31,   4,
                       2,    8,    10, 0,  0,    0,    7,    0,    0,    0,    8, 0};
    seal(packet, 40);
    tcp::Segment segment;
    assert(tcp::decode(input(packet, 40), segment) == internet::Decode::okay);
    assert(segment.header.source == 1234 && segment.header.destination == 80 &&
           segment.header.sequence == UINT32_MAX && segment.sequence_length() == 1 &&
           segment.payload.size == 0 && segment.options.mss == 1460 && segment.options.has_scale &&
           segment.options.scale == 14 && segment.options.sack_permitted &&
           segment.options.timestamp == 7 && segment.options.echo == 8);
    packet[13] = tcp::ack;
    seal(packet, 40);
    assert(tcp::decode(input(packet, 40), segment) == internet::Decode::okay &&
           !segment.options.has_mss && !segment.options.has_scale &&
           !segment.options.sack_permitted && segment.options.has_timestamp);
    packet[13] = tcp::syn;
    packet[25] = 1;
    seal(packet, 40);
    assert(tcp::decode(input(packet, 40), segment) == internet::Decode::okay &&
           segment.options.has_mss && segment.options.malformed_tail && !segment.options.has_scale);
    // A valid-length but unknown option is skipped; EOL ignores trailing bytes.
    uint8_t opts[]{99, 4, 0xff, 0xff, 2, 4, 0x02, 0x18, 0, 255, 255, 255};
    auto parsed = tcp::options({opts, sizeof(opts)}, tcp::syn);
    assert(parsed.has_mss && parsed.mss == 536 && !parsed.malformed_tail);
    opts[0] = 3; // Bad known-option length is ignored, without hiding the following MSS.
    parsed = tcp::options({opts, sizeof(opts)}, tcp::syn);
    assert(!parsed.has_scale && parsed.has_mss);
    uint8_t duplicate[]{2, 4, 0x05, 0xb4, 2, 4, 0x02, 0x18};
    assert(tcp::options({duplicate, sizeof(duplicate)}, tcp::syn).mss == 536);
    packet[12] = 0x40;
    seal(packet, 40);
    segment.header.sequence = 77;
    assert(tcp::decode(input(packet, 40), segment) == internet::Decode::malformed &&
           segment.header.sequence == 77);
    packet[12] = 0xf0;
    seal(packet, 40);
    assert(tcp::decode(input(packet, 40), segment) == internet::Decode::malformed);
    packet[12] = 0x50;
    seal(packet, 40);
    packet[39] ^= 1;
    assert(tcp::decode(input(packet, 40), segment) == internet::Decode::checksum);
    packet[39] ^= 1;
    auto ip = input(packet, 40);
    ip.more_fragments = true;
    assert(tcp::decode(ip, segment) == internet::Decode::fragment);
    ip = input(packet, 40);
    ip.protocol = 17;
    assert(tcp::decode(ip, segment) == internet::Decode::unsupported);
    for (unsigned size = 0; size < 20; ++size)
        assert(tcp::decode(input(packet, size), segment) == internet::Decode::truncated);
    // TCP has no UDP-style zero-checksum exemption.
    packet[16] = packet[17] = 0;
    assert(tcp::decode(input(packet, 40), segment) == internet::Decode::checksum);
}

void encode() {
    uint8_t data[17]{}, packet[128]{}, before[128]{};
    for (unsigned i = 0; i < sizeof(data); ++i)
        data[i] = uint8_t(i * 37);
    tcp::Header h{1234, 80, UINT32_MAX, 42, 32768, 0, uint8_t(tcp::ack | tcp::fin)};
    tcp::Options opts;
    opts.has_timestamp = true;
    opts.timestamp = 123;
    opts.echo = 7;
    opts.sacks = 2;
    opts.blocks[0] = {0xfffffffe, 4};
    opts.blocks[1] = {20, 40};
    const auto size =
        tcp::encode(source, destination, h, opts, {data, sizeof(data)}, packet, sizeof(packet));
    assert(size == 65 && !oracle(packet, size));
    tcp::Segment segment;
    assert(tcp::decode(input(packet, size), segment) == internet::Decode::okay &&
           segment.options.sacks == 2 && segment.options.blocks[0].last == 4 &&
           segment.options.timestamp == 123 && segment.payload.size == sizeof(data) &&
           segment.sequence_length() == sizeof(data) + 1 &&
           !memcmp(segment.payload.data, data, sizeof(data)));
    memcpy(before, packet, sizeof(packet));
    assert(!tcp::encode(source, destination, h, opts, {data, sizeof(data)}, packet, size - 1) &&
           !memcmp(before, packet, sizeof(packet)));
    opts.sacks = 4;
    assert(!tcp::encode(source, destination, h, opts, {}, packet,
                        sizeof(packet))); // Timestamp + 4 blocks > 40.
    opts.sacks = 1;
    opts.blocks[0] = {7, 7};
    assert(!tcp::encode(source, destination, h, opts, {}, packet, sizeof(packet)));
    opts = {};
    opts.has_mss = true;
    opts.mss = 1460;
    assert(!tcp::encode(source, destination, h, opts, {}, packet,
                        sizeof(packet))); // Negotiation outside SYN.
    h.flags = tcp::syn;
    assert(tcp::encode(source, destination, h, opts, {}, packet, sizeof(packet)) == 24);
    // A zero TCP checksum field is valid only when the complete checksum verifies.
    h.flags = tcp::ack;
    opts = {};
    uint8_t zero_sum[2]{};
    assert(tcp::encode(source, destination, h, opts, {zero_sum, 2}, packet, sizeof(packet)) == 22);
    zero_sum[0] = packet[16];
    zero_sum[1] = packet[17];
    assert(tcp::encode(source, destination, h, opts, {zero_sum, 2}, packet, sizeof(packet)) == 22 &&
           !packet[16] && !packet[17] && !oracle(packet, 22) &&
           tcp::decode(input(packet, 22), segment) == internet::Decode::okay);
}

void bounded_input() {
    auto* pages = static_cast<uint8_t*>(
        mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(pages != MAP_FAILED && !mprotect(pages + 4096, 4096, PROT_NONE));
    uint32_t random = 123;
    for (unsigned round = 0; round < 10000; ++round) {
        random = random * 1664525 + 1013904223;
        const size_t size = 20 + random % 77;
        auto* packet = pages + 4096 - size;
        for (size_t i = 0; i < size; ++i) {
            random = random * 1664525 + 1013904223;
            packet[i] = uint8_t(random >> 24);
        }
        if (round & 1)
            seal(packet, size); // Reach option parsing, not just checksum rejection.
        tcp::Segment segment;
        segment.header.sequence = 77;
        const auto result = tcp::decode(input(packet, size), segment);
        if (result == internet::Decode::okay) {
            assert(segment.payload.data >= packet + 20 &&
                   segment.payload.data + segment.payload.size == pages + 4096);
            assert(segment.options.sacks <= 4 && segment.options.scale <= 14);
            assert(!oracle(packet, size));
        } else
            assert(segment.header.sequence == 77);
    }
    assert(!munmap(pages, 8192));
}
}

extern "C" int tunix_network_tcp_test() {
    sequences();
    wire();
    encode();
    bounded_input();
    puts("network TCP: sequence arithmetic, checked wire and options passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_tcp_test();
}
#endif

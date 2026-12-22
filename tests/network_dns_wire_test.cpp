// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/resolver/wire.hpp"
#include "userspace/services/network/resolver/tcp_frame.hpp"
#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

using namespace network::resolver;

namespace {
void names() {
    Name name, same;
    assert(Name::parse("WWW.Example.", 12, name));
    assert(Name::parse("www.example", 11, same) && name == same);
    const uint8_t expected[]{3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0};
    assert(name.size() == sizeof(expected) && !memcmp(name.data(), expected, sizeof(expected)));
    const char* bad[]{"", ".a", "a..b", "a..", "a b", "a/b", "a\\b"};
    for (auto text : bad) {
        assert(!Name::parse(text, strlen(text), same) && same == name);
    }
    const char nul[]{'a', 0, 'b'};
    assert(!Name::parse(nul, sizeof(nul), same) && same == name);
    char maximum[254];
    memset(maximum, 'a', 253);
    maximum[63] = maximum[127] = maximum[191] = '.';
    assert(Name::parse(maximum, 253, same) && same.size() == 255);
    maximum[253] = 'a';
    assert(!Name::parse(maximum, 254, name));
    size_t at = 0;
    assert(Name::decode(same.data(), same.size(), at, name) && at == 255 && name == same);
    uint8_t long_label[66]{};
    long_label[0] = 64;
    at = 0;
    assert(!Name::decode(long_label, sizeof(long_label), at, name) && at == 0);

    // Names retain label boundaries, including literal dots/NUL in opaque labels.
    const uint8_t opaque[]{3, 'a', '.', 0, 0};
    at = 0;
    assert(Name::decode(opaque, sizeof(opaque), at, name) && at == sizeof(opaque));
    assert(Name::parse("a", 1, same) && name != same);
    uint8_t packet[]{1, 'A', 0, 0xc0, 0, 0xc0, 3};
    at = 5;
    assert(Name::decode(packet, sizeof(packet), at, name) && at == 7 && name == same);

    uint8_t chain[3 + 2 * 200]{1, 'A', 0};
    for (size_t pointer = 3, target = 0; pointer < sizeof(chain); pointer += 2) {
        write16(chain + pointer, 0xc000 | target);
        target = pointer;
    }
    at = sizeof(chain) - 2;
    assert(Name::decode(chain, sizeof(chain), at, name) && at == sizeof(chain) && name == same);
    write16(chain + 3, 0xc000 | (sizeof(chain) - 2));
    at = sizeof(chain) - 2;
    assert(!Name::decode(chain, sizeof(chain), at, name) && at == sizeof(chain) - 2 &&
           name == same);

    const uint8_t cycle[]{0xc0, 2, 0xc0, 0};
    at = 0;
    assert(!Name::decode(cycle, sizeof(cycle), at, name) && at == 0 && name == same);
    const uint8_t invalid[][2]{{0xc0, 255}, {0xc0, 0}, {0x40, 0}, {0x80, 0}, {1, 0}};
    for (const auto& bytes : invalid) {
        at = 0;
        assert(!Name::decode(bytes, sizeof(bytes), at, name) && at == 0 && name == same);
    }
}

Question question() {
    Question q;
    q.id = 0xbeef;
    assert(Name::parse("www.example", 11, q.name));
    return q;
}

struct Packet {
    uint8_t data[4096]{};
    size_t size{};

    explicit Packet(bool edns = false) {
        size = query(question(), data, sizeof(data), edns ? 1232 : 0);
        assert(size >= 29 && size <= sizeof(data));
        data[2] = 0x81;
        data[3] = 0x80;
    }

    void word(unsigned value) {
        assert(size + 2 <= sizeof(data));
        data[size++] = value >> 8;
        data[size++] = value;
    }

    void dword(uint32_t value) {
        word(value >> 16);
        word(value);
    }

    void byte(unsigned value) {
        assert(size < sizeof(data));
        data[size++] = value;
    }

    void rr(Type type, unsigned length, unsigned klass = 1, uint32_t ttl = 60) {
        word(0xc00c);
        word(unsigned(type));
        word(klass);
        dword(ttl);
        word(length);
    }

    Match parse(Response& response) {
        return Response::parse({data, size}, question(), response);
    }
};

void encoding() {
    uint8_t output[512];
    memset(output, 0xaa, sizeof(output));
    const uint8_t expected[]{0xbe, 0xef, 1, 0,   0,   1,   0,   0,   0,   0,   0, 1, 3, 'w',
                             'w',  'w',  7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0, 0, 1, 0,
                             1,    0,    0, 41,  4,   208, 0,   0,   0,   0,   0, 0};
    assert(!query(question(), output, sizeof(expected) - 1));
    for (auto c : output)
        assert(c == 0xaa);
    assert(query(question(), output, sizeof(output)) == sizeof(expected));
    assert(!memcmp(output, expected, sizeof(expected)) && output[sizeof(expected)] == 0xaa);
    assert(!query(question(), output, sizeof(output), 511));
    assert(!query(question(), output, sizeof(output), 4097));
    auto q = question();
    q.type = Type::soa;
    assert(!query(q, output, sizeof(output)));
}

void records() {
    Packet packet;
    packet.data[7] = 2;
    packet.rr(Type::cname, 8);
    packet.byte(5);
    for (char c : "alias")
        if (c)
            packet.byte(c);
    packet.word(0xc010); // Pointer to the question's 'example' label.
    packet.byte(5);
    for (char c : "alias")
        if (c)
            packet.byte(c);
    packet.word(0xc010);
    packet.word(1);
    packet.word(1);
    packet.dword(30);
    packet.word(4);
    packet.byte(192);
    packet.byte(0);
    packet.byte(2);
    packet.byte(1);
    Response response;
    assert(packet.parse(response) == Match::okay && response.answers == 2 && !response.rcode);
    auto it = response.records();
    Record first, second;
    Name alias;
    assert(it.next(first) && first.type == Type::cname && first.section == 0);
    assert(response.name_data(first, alias));
    assert(it.next(second) && second.owner == alias && second.data.size == 4 &&
           second.data.data[3] == 1);
    assert(it.done() && !it.next(second) && it.offset() == packet.size);
    const auto saved = response.packet.data;
    for (size_t size = 0; size < packet.size; ++size) {
        assert(Response::parse({packet.data, size}, question(), response) != Match::okay);
        assert(response.packet.data == saved);
    }
    packet.data[1] ^= 1;
    assert(packet.parse(response) == Match::unrelated);
    packet.data[1] ^= 1;
    packet.data[13] = 'X';
    assert(packet.parse(response) == Match::unrelated);
    packet.data[13] = 'w';
    packet.data[2] |= 2;
    packet.size = 29;
    assert(packet.parse(response) == Match::truncated && response.packet.data == saved);

    Packet soa;
    soa.data[3] |= 3;
    soa.data[9] = 1;
    soa.rr(Type::soa, 24, 1, 100);
    soa.word(0xc00c);
    soa.word(0xc00c);
    for (unsigned i = 0; i < 4; ++i)
        soa.dword(i + 1);
    soa.dword(15);
    assert(soa.parse(response) == Match::okay && response.rcode == 3);
    auto records = response.records();
    Record r;
    uint32_t ttl = 0;
    assert(records.next(r) && r.section == 1 && response.soa_ttl(r, ttl) && ttl == 15);
    r.ttl |= 0x80000000u;
    assert(response.soa_ttl(r, ttl) && ttl == 0);
    r.ttl = 100;
    soa.data[soa.size - 1] = 150;
    assert(soa.parse(response) == Match::okay && response.soa_ttl(r, ttl) && ttl == 100);
    soa.size--;
    assert(soa.parse(response) == Match::malformed);

    Packet ipv6;
    ipv6.data[7] = 1;
    ipv6.rr(Type::aaaa, 16);
    for (unsigned i = 0; i < 16; ++i)
        ipv6.byte(i);
    assert(ipv6.parse(response) == Match::okay);
    ipv6.data[ipv6.size - 17] = 15; // RDLENGTH: invalid AAAA and trailing byte.
    assert(ipv6.parse(response) == Match::malformed);
}

void hostile() {
    Response response;
    Packet edns(true);
    assert(edns.parse(response) == Match::okay);
    edns.data[edns.size - 6] = 1; // EDNS extended RCODE.
    assert(edns.parse(response) == Match::okay && response.rcode == 16);
    edns.data[edns.size - 5] = 1; // Unsupported EDNS version.
    assert(edns.parse(response) == Match::unsupported);
    Packet options(true);
    options.data[options.size - 1] = 4;
    options.word(1);
    options.word(1); // Option claims a missing payload byte.
    assert(options.parse(response) == Match::malformed);
    Packet excessive;
    excessive.data[6] = 1;
    excessive.data[7] = 1;
    assert(excessive.parse(response) == Match::malformed);
    Packet trailing;
    trailing.byte(0);
    assert(trailing.parse(response) == Match::malformed);
    Packet broken;
    broken.data[7] = 1;
    broken.rr(Type::cname, 1);
    broken.byte(0xc0);
    assert(broken.parse(response) == Match::malformed);
    broken.data[broken.size - 1] = 0; // Root CNAME is well framed (semantic policy is separate).
    assert(broken.parse(response) == Match::okay);

    uint32_t random = 93;
    for (unsigned trial = 0; trial < 20000; ++trial) {
        Packet fuzz;
        auto next = [&] { return random = random * 1664525u + 1013904223u; };
        fuzz.data[7] = next() % 4;
        fuzz.data[9] = next() % 4;
        fuzz.data[11] = next() % 4;
        const auto append = next() % 512;
        for (unsigned i = 0; i < append; ++i)
            fuzz.byte(next() >> 24);
        (void)fuzz.parse(response);
        size_t at = next() % fuzz.size;
        Name name;
        (void)Name::decode(fuzz.data, fuzz.size, at, name);
    }
}

void tcp_frames() {
    Packet packet;
    uint8_t stream[128]{};
    stream[0] = packet.size >> 8;
    stream[1] = packet.size;
    memcpy(stream + 2, packet.data, packet.size);
    const auto total = packet.size + 2;
    memcpy(stream + total, stream, total);
    for (size_t split = 0; split <= total; ++split) {
        uint8_t backing[64]{};
        TcpFrame frame(backing, sizeof(backing));
        assert(!frame.partial());
        size_t used;
        frame.feed({stream, split}, used);
        assert(used == split);
        assert(frame.feed({stream + split, 2 * total - split}, used) == TcpFrame::State::complete);
        assert(used == total - split);
        auto message = frame.message();
        Response response;
        assert(message.size == packet.size &&
               Response::parse(message, question(), response) == Match::okay);
        assert(frame.feed({stream + total, total}, used) == TcpFrame::State::complete && !used);
        assert(frame.release() && !frame.partial());
        assert(frame.feed({stream + total, total}, used) == TcpFrame::State::complete &&
               used == total);
    }
    uint8_t backing[64]{};
    TcpFrame bytes(backing, sizeof(backing));
    for (size_t at = 0; at < total; ++at) {
        size_t used = 99;
        assert(bytes.feed({stream + at, 1}, used) ==
               (at + 1 == total ? TcpFrame::State::complete : TcpFrame::State::incomplete));
        assert(used == 1 && bytes.partial() == (at + 1 != total));
    }
    const uint8_t bad[][2]{{0, 0}, {0, 11}, {255, 255}};
    for (const auto& header : bad) {
        TcpFrame frame(backing, sizeof(backing));
        size_t used;
        const auto expected =
            header[0] == 255 ? TcpFrame::State::capacity : TcpFrame::State::malformed;
        assert(frame.feed({header, 2}, used) == expected && used == 2);
        assert(!frame.release() && frame.feed({stream, total}, used) == expected && !used);
    }
    TcpFrame owned;
    static uint8_t payload[UINT16_MAX];
    for (unsigned i = 0; i < sizeof(payload); ++i)
        payload[i] = i % 251;
    size_t used;
    assert(owned.feed({bad[2], 2}, used) == TcpFrame::State::incomplete && used == 2);
    assert(owned.feed({payload, 17}, used) == TcpFrame::State::incomplete && used == 17);
    assert(owned.feed({payload + 17, sizeof(payload) - 17}, used) == TcpFrame::State::complete &&
           owned.message().size == sizeof(payload) &&
           !memcmp(owned.message().data, payload, sizeof(payload)) && owned.release());
    assert(owned.feed({stream, total}, used) == TcpFrame::State::complete && used == total);
}

void boundaries() {
    // Put every possible short tail immediately before a real inaccessible page.
    const size_t page = 4096;
    auto* data = static_cast<uint8_t*>(
        mmap(nullptr, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(data != MAP_FAILED && !mprotect(data + page, page, PROT_NONE));
    for (size_t size = 0; size < 128; ++size) {
        auto* tail = data + page - size;
        if (size)
            memset(tail, 0xc0, size);
        size_t at = 0;
        Name name;
        Response response;
        assert(!Name::decode(tail, size, at, name));
        assert(Response::parse({tail, size}, question(), response) != Match::okay);
    }
    assert(!munmap(data, page * 2));
}
}

extern "C" int tunix_network_dns_wire_test() {
    names();
    encoding();
    records();
    hostile();
    tcp_frames();
    boundaries();
    puts(
        "network DNS wire: canonical names, compression, matched envelopes, EDNS and hostile bounds passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_dns_wire_test();
}
#endif

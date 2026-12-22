// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "address.hpp"

namespace network::ipv6 {
using internet::Bytes;
using internet::read16;
using internet::read32;
using internet::write16;
using internet::write32;

inline constexpr unsigned minimum_mtu = 1280, header_bytes = 40;
inline constexpr uint8_t icmp_protocol = 58, udp_protocol = 17, tcp_protocol = 6;
enum class Decode { okay, truncated, malformed, unsupported, fragment, discard, parameter };

/** A private borrowed IPv6 view. Fragmented payload is never transport input.
 * Atomic fragments carry fragmented=true for protocols that forbid them. */
struct Packet {
    Address source{}, destination{};
    Bytes payload{}, original{};
    uint32_t flow_label{}, identification{};
    uint16_t fragment_offset{}, router_alert{};
    uint8_t next{}, hop_limit{}, traffic_class{};
    bool more_fragments{}, fragmented{}, has_router_alert{};
    uint32_t next_pointer = 6;
    uint32_t fragment_header{}, fragment_previous{}; ///< Removal points for reassembly.
};

/** ICMPv6 Parameter Problem metadata. notify_on_multicast implements option
 * action 10. A discard result intentionally supplies no ICMP permission. */
struct Problem {
    uint32_t pointer{};
    uint8_t code{};
    bool notify_on_multicast{};
};

/** Walk the extension chain within the declared payload. Option headers use
 * Linux's default non-padding TLV count. ESP/AH, jumbograms and nonlocal routing
 * headers have explicit outcomes. */
inline Decode decode(Bytes bytes, Packet& output, Problem* problem = nullptr) {
    if (problem)
        *problem = {};
    auto parameter = [&](uint32_t at, unsigned code = 0, bool multicast = false) {
        if (problem)
            *problem = {at, uint8_t(code), multicast};
        return Decode::parameter;
    };
    if (!bytes.data || bytes.size < header_bytes)
        return Decode::truncated;
    const auto* p = bytes.data;
    if (p[0] >> 4 != 6)
        return Decode::unsupported;
    const size_t payload = read16(p + 4);
    if (payload > bytes.size - header_bytes)
        return Decode::truncated;
    if (!payload && p[6] != 59)
        return Decode::unsupported;
    const size_t end = header_bytes + payload;
    Packet packet;
    memcpy(packet.source.bytes, p + 8, 16);
    memcpy(packet.destination.bytes, p + 24, 16);
    packet.flow_label = read32(p) & 0xfffff;
    packet.traffic_class = uint8_t(read32(p) >> 20);
    packet.hop_limit = p[7];
    packet.original = {p, end};
    packet.next = p[6];
    size_t at = header_bytes;
    for (;;) {
        const auto next = packet.next;
        if (next == 59) {
            packet.payload = {p + at, 0};
            output = packet;
            return Decode::okay;
        }
        if (next == 50 || next == 51)
            return Decode::unsupported;
        if (next != 0 && next != 43 && next != 44 && next != 60) {
            packet.payload = {p + at, end - at};
            output = packet;
            return Decode::okay;
        }
        if (next == 0 && at != header_bytes)
            return parameter(packet.next_pointer, 1);
        if (next == 44) {
            if (packet.fragmented || end - at < 8)
                return Decode::malformed;
            const auto flags = read16(p + at + 2);
            if (p[at + 1] || (flags & 6))
                return Decode::malformed;
            packet.fragmented = true;
            packet.fragment_header = at;
            packet.fragment_previous = packet.next_pointer;
            packet.fragment_offset = flags & 0xfff8;
            packet.more_fragments = flags & 1;
            packet.identification = read32(p + at + 4);
            packet.next_pointer = at;
            packet.next = p[at];
            at += 8;
            if (packet.fragment_offset || packet.more_fragments) {
                const auto length = end - at;
                if (!length || (packet.more_fragments && length % 8) ||
                    length + packet.fragment_offset > 65535)
                    return Decode::malformed;
                packet.payload = {p + at, length};
                output = packet;
                return Decode::fragment;
            }
            continue;
        }
        if (end - at < 8)
            return Decode::malformed;
        const auto length = (size_t(p[at + 1]) + 1) * 8;
        if (length > end - at)
            return Decode::malformed;
        if (next == 43) {
            // Type 0 is deprecated. Any supported routing type with zero
            // Segments Left is processed as an ordinary terminal host packet.
            if (!p[at + 2] || p[at + 3])
                return parameter(at + 2);
        } else {
            constexpr unsigned max_options = 8, max_padding = 7;
            unsigned options = 0, padding = 0;
            for (size_t option = at + 2; option < at + length;) {
                const auto kind = p[option];
                if (!kind) {
                    if (++padding > max_padding)
                        return Decode::discard;
                    ++option;
                    continue;
                }
                if (at + length - option < 2 || p[option + 1] > at + length - option - 2)
                    return Decode::malformed;
                const auto size = p[option + 1];
                if (kind == 1) {
                    padding += size + 2;
                    if (padding > max_padding)
                        return Decode::discard;
                    for (unsigned i = 0; i < size; ++i)
                        if (p[option + 2 + i])
                            return Decode::discard;
                    option += size + 2;
                    continue;
                }
                if (++options > max_options)
                    return Decode::discard;
                padding = 0;
                if (kind == 5 && next == 0) {
                    if (size != 2 || packet.has_router_alert)
                        return Decode::malformed;
                    packet.has_router_alert = true;
                    packet.router_alert = read16(p + option + 2);
                } else {
                    const auto action = kind >> 6;
                    if (action == 1 || (action == 3 && packet.destination.multicast()))
                        return Decode::discard;
                    if (action >= 2)
                        return parameter(option, 2, action == 2);
                }
                option += size + 2;
            }
        }
        packet.next_pointer = at;
        packet.next = p[at];
        at += length;
    }
}

/** RFC 8200 pseudoheader over exactly the final upper-layer span. Reuses the
 * shared checksum implementation, including its optional AVX2 accumulation. */
inline uint16_t checksum(Address source, Address destination, uint8_t protocol, Bytes bytes) {
    uint8_t tail[8]{};
    write32(tail, uint32_t(bytes.size));
    tail[7] = protocol;
    internet::Checksum sum;
    sum.add({source.bytes, 16});
    sum.add({destination.bytes, 16});
    sum.add({tail, sizeof(tail)});
    sum.add(bytes);
    return sum.value();
}

/** Compose an ordinary IPv6 packet. Capacity failures leave output intact. */
inline size_t encode(Address source, Address destination, uint8_t protocol, unsigned hop_limit,
                     Bytes payload, uint8_t* output, size_t capacity) {
    if (!output || (payload.size && !payload.data) || payload.size > 65535 || hop_limit > 255 ||
        capacity < header_bytes || payload.size > capacity - header_bytes)
        return 0;
    memset(output, 0, header_bytes);
    output[0] = 0x60;
    write16(output + 4, payload.size);
    output[6] = protocol;
    output[7] = hop_limit;
    memcpy(output + 8, source.bytes, 16);
    memcpy(output + 24, destination.bytes, 16);
    if (payload.size)
        memcpy(output + header_bytes, payload.data, payload.size);
    return header_bytes + payload.size;
}

struct Datagram {
    uint16_t source{}, destination{};
    Bytes payload{};
};

inline bool decode_udp(const Packet& packet, Datagram& out) {
    const auto bytes = packet.payload;
    if (packet.next != udp_protocol || packet.more_fragments || packet.fragment_offset ||
        bytes.size < 8 || !read16(bytes.data + 2) || !read16(bytes.data + 6))
        return false;
    const auto length = read16(bytes.data + 4);
    if (length < 8 || length != bytes.size ||
        checksum(packet.source, packet.destination, udp_protocol, bytes))
        return false;
    out = {read16(bytes.data), read16(bytes.data + 2), {bytes.data + 8, size_t(length - 8)}};
    return true;
}

inline size_t encode_udp(Address source, Address destination, uint16_t source_port,
                         uint16_t destination_port, Bytes payload, uint8_t* output,
                         size_t capacity) {
    if (!output || !destination_port || payload.size > 65527 || capacity < payload.size + 8 ||
        (payload.size && !payload.data))
        return 0;
    write16(output, source_port);
    write16(output + 2, destination_port);
    write16(output + 4, payload.size + 8);
    write16(output + 6, 0);
    if (payload.size)
        memcpy(output + 8, payload.data, payload.size);
    const auto value = checksum(source, destination, udp_protocol, {output, payload.size + 8});
    write16(output + 6, value ? value : uint16_t(0xffff));
    return payload.size + 8;
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if TUNIX_NETWORK_CHECKSUM_AVX2 && defined(__AVX2__)
#include <immintrin.h>
#endif

namespace network::internet {
/** Borrowed immutable packet bytes, valid only while the owner retains its packet
 * pin. Decode a private snapshot, never DMA or concurrently mutable peer storage.
 * Numeric IPv4 addresses use network-significance order (10.0.0.1 = 0x0a000001).
 */
struct Bytes {
    const uint8_t* data{};
    size_t size{};
};

inline uint16_t read16(const uint8_t* p) {
    return uint16_t(p[0]) << 8 | p[1];
}

inline uint32_t read32(const uint8_t* p) {
    return uint32_t(read16(p)) << 16 | read16(p + 2);
}

inline void write16(uint8_t* p, uint16_t value) {
    p[0] = uint8_t(value >> 8);
    p[1] = uint8_t(value);
}

inline void write32(uint8_t* p, uint32_t value) {
    write16(p, uint16_t(value >> 16));
    write16(p + 2, uint16_t(value));
}

/** RFC 1071 checksum accumulator. An odd trailing byte carries across segments;
 * Nonempty inputs must point to readable private storage.
 * value() pads only the final byte. Bounded accumulation avoids overflow even
 * for large inputs; the word loop permits ordinary compiler vectorization.
 */
class Checksum {
    uint32_t sum_{};
    uint8_t pending_{};
    bool odd_{};

    void fold() {
        sum_ = (sum_ & 0xffff) + (sum_ >> 16);
        sum_ = (sum_ & 0xffff) + (sum_ >> 16);
    }

public:
    void add(Bytes bytes) {
        const auto* p = bytes.data;
        auto count = bytes.size;
        if (!count)
            return;
        if (odd_) {
            sum_ += (uint32_t(pending_) << 8) | *p++;
            --count;
            odd_ = false;
        }
#if TUNIX_NETWORK_CHECKSUM_AVX2 && defined(__AVX2__)
        // Sum even/odd bytes separately with AVX2 SAD, then restore network
        // significance. Every load stays inside the caller's readable extent.
        // Bound each block so the final scalar accumulation cannot overflow.
        while (count >= 256) {
            const auto block = (count < 32768 ? count : 32768) & ~size_t(31);
            const auto mask = _mm256_set1_epi16(255), zero = _mm256_setzero_si256();
            auto even = zero, odd = zero;
            for (size_t i = 0; i < block; i += 32) {
                const auto words = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
                even = _mm256_add_epi64(even, _mm256_sad_epu8(_mm256_and_si256(words, mask), zero));
                odd = _mm256_add_epi64(odd, _mm256_sad_epu8(_mm256_srli_epi16(words, 8), zero));
            }
            uint64_t high[4], low[4];
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(high), even);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(low), odd);
            for (unsigned i = 0; i < 4; ++i)
                sum_ += uint32_t((high[i] << 8) + low[i]);
            fold();
            p += block;
            count -= block;
        }
#endif
        while (count >= 2) {
            const auto words = count / 2 < 16384 ? count / 2 : 16384;
            for (size_t i = 0; i < words; ++i)
                sum_ += read16(p + 2 * i);
            p += words * 2;
            count -= words * 2;
            fold();
        }
        if (count) {
            pending_ = *p;
            odd_ = true;
        }
        fold();
    }

    uint16_t value() const {
        uint32_t sum = sum_ + (odd_ ? uint32_t(pending_) << 8 : 0);
        sum = (sum & 0xffff) + (sum >> 16);
        sum = (sum & 0xffff) + (sum >> 16);
        return uint16_t(~sum);
    }
};

inline uint16_t checksum(Bytes bytes) {
    Checksum sum;
    sum.add(bytes);
    return sum.value();
}

struct Mac {
    uint8_t bytes[6]{};

    bool operator==(const Mac& other) const {
        return !memcmp(bytes, other.bytes, sizeof(bytes));
    }

    bool unicast() const {
        uint8_t any = 0;
        for (auto b : bytes)
            any |= b;
        return any && !(bytes[0] & 1);
    }
};

enum class Decode { okay, truncated, unsupported, malformed, checksum, fragment, option };

struct Ethernet {
    Mac destination{}, source{};
    uint16_t type{};
    Bytes payload{}; ///< Includes possible Ethernet padding; upper layer sets its own length.
};

inline Decode ethernet(Bytes packet, Ethernet& output) {
    if (!packet.data || packet.size < 14)
        return Decode::truncated;
    Ethernet next;
    memcpy(next.destination.bytes, packet.data, 6);
    memcpy(next.source.bytes, packet.data + 6, 6);
    next.type = read16(packet.data + 12);
    if (next.type != 0x0800 && next.type != 0x0806 && next.type != 0x86dd)
        return Decode::unsupported;
    next.payload = {packet.data + 14, packet.size - 14};
    output = next;
    return Decode::okay;
}

/** Syntactic Ethernet/IPv4 ARP view, not permission to update a neighbor cache.
 * A zero sender IPv4 address is retained for address-conflict probes. Owner policy
 * must validate on-link addresses, targets, duplicates and requested learning.
 */
struct Arp {
    uint16_t operation{};
    Mac sender{}, target{};
    uint32_t sender_ip{}, target_ip{};
};

inline Decode arp(const Ethernet& frame, Arp& output) {
    if (frame.type != 0x0806)
        return Decode::unsupported;
    if (!frame.payload.data || frame.payload.size < 28)
        return Decode::truncated;
    const auto* p = frame.payload.data;
    if (read16(p) != 1 || read16(p + 2) != 0x0800 || p[4] != 6 || p[5] != 4)
        return Decode::unsupported;
    Arp next;
    next.operation = read16(p + 6);
    if (next.operation != 1 && next.operation != 2)
        return Decode::unsupported;
    memcpy(next.sender.bytes, p + 8, 6);
    memcpy(next.target.bytes, p + 18, 6);
    if (!next.sender.unicast() || !(next.sender == frame.source))
        return Decode::malformed;
    next.sender_ip = read32(p + 14);
    next.target_ip = read32(p + 24);
    output = next;
    return Decode::okay;
}

struct IPv4 {
    uint32_t source{}, destination{};
    uint16_t identification{}, fragment_offset{}; ///< Offset in bytes, not wire eight-byte units.
    uint8_t protocol{}, ttl{}, traffic_class{};
    bool more_fragments{}, dont_fragment{}, source_route{}, substantive_options{};
    Bytes header{}, options{}, payload{};
};

/** Header validation only: no address admission, TTL handling, option execution,
 * reassembly or ICMP generation. This follows the pinned FreeBSD ip_input check
 * ordering with native byte views; it does not import mbuf/offload assumptions.
 * Output changes only on success; callers provide synchronization. Padding never leaks into payload length.
 */
inline Decode ipv4(Bytes packet, IPv4& output) {
    if (!packet.data || packet.size < 20)
        return Decode::truncated;
    const auto* p = packet.data;
    if ((p[0] >> 4) != 4)
        return Decode::unsupported;
    const unsigned header = (p[0] & 15) * 4;
    if (header < 20)
        return Decode::malformed;
    if (header > packet.size)
        return Decode::truncated;
    if (checksum({p, header}))
        return Decode::checksum;
    const auto total = read16(p + 2);
    if (total < header)
        return Decode::malformed;
    if (total > packet.size)
        return Decode::truncated;
    const auto flags = read16(p + 6);
    const unsigned offset = (flags & 0x1fff) * 8u;
    const unsigned payload = total - header;
    const bool more = flags & 0x2000, df = flags & 0x4000;
    if ((flags & 0x8000) || (df && (offset || more)) ||
        ((offset || more) && (!payload || offset + payload > 65515)) || (more && payload % 8))
        return Decode::fragment;
    IPv4 next;
    for (unsigned i = 20; i < header;) {
        const auto kind = p[i];
        if (!kind) {
            for (++i; i < header; ++i)
                if (p[i])
                    return Decode::option;
            break;
        }
        if (kind == 1) {
            ++i;
            continue;
        }
        if (i + 1 >= header || p[i + 1] < 2 || unsigned(p[i + 1]) > header - i)
            return Decode::option;
        if (offset && !(kind & 0x80))
            return Decode::option;
        next.substantive_options = true;
        next.source_route |= kind == 131 || kind == 137;
        i += p[i + 1];
    }
    next.source = read32(p + 12);
    next.destination = read32(p + 16);
    next.identification = read16(p + 4);
    next.fragment_offset = uint16_t(offset);
    next.protocol = p[9];
    next.ttl = p[8];
    next.traffic_class = p[1];
    next.more_fragments = more;
    next.dont_fragment = df;
    next.header = {p, header};
    next.options = {p + 20, header - 20};
    next.payload = {p + header, payload};
    output = next;
    return Decode::okay;
}
}

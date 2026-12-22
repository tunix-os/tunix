// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "wire.hpp"
#include "../fragments.hpp"

namespace network::ipv6 {
using network::FragmentBudget;

class Reassembly {
    struct Key {
        Address source, destination;
        uint32_t id;

        bool operator==(const Key&) const = default;

        uint64_t hash(uint64_t seed) const {
            uint64_t out = seed ^ id;
            for (size_t i = 0; i < sizeof(source.bytes); ++i) {
                out ^= uint64_t(source.bytes[i]) << 8 | destination.bytes[i];
                out *= 0x100000001b3ull;
            }
            return out ^ (out >> 32);
        }
    };

    fragments::Queue<Key, 60000000000ull, 8, UINT16_MAX> queue_;

    /** RFC 7112 requires the first fragment to contain the complete header
     * chain. Unknown upper protocols still need one byte, while TCP's data
     * offset and UDP/ICMP fixed headers must fit that first fragment. */
    static bool complete_headers(uint8_t next, Bytes bytes) {
        size_t at = 0;
        while (next == 60 || next == 43) {
            if (bytes.size - at < 8)
                return false;
            const size_t length = (size_t(bytes.data[at + 1]) + 1) * 8;
            if (length > bytes.size - at)
                return false;
            next = bytes.data[at];
            at += length;
        }
        if (next == 44 || next == 0 || next == 50 || next == 51)
            return false;
        if (next == 59)
            return true;
        const auto remaining = bytes.size - at;
        if (next == 6)
            return remaining >= 20 && (bytes.data[at + 12] >> 4) >= 5 &&
                   size_t(bytes.data[at + 12] >> 4) * 4 <= remaining;
        return remaining >= ((next == 17 || next == 58) ? 8u : 1u);
    }

public:
    using Result = fragments::Result;

    explicit Reassembly(FragmentBudget& budget) : queue_(budget) {}

    void seed(uint64_t value) {
        queue_.seed(value);
    }

    uint64_t deadline() const {
        return queue_.deadline();
    }

    void clear() {
        queue_.clear();
    }

    template <class Expired>
    void tick(uint64_t now, configuration::Buffer<uint8_t>& scratch, Expired notify) {
        queue_.tick(now, scratch, [&](const Key&, Bytes prefix, Bytes payload) {
            notify(Bytes{prefix.data, prefix.size + payload.size});
        });
    }

    Result insert(const Packet& packet, uint64_t now, configuration::Buffer<uint8_t>& output,
                  size_t& size) {
        const size_t prefix = packet.fragment_header;
        const size_t offset = packet.fragment_offset;
        const bool shape = packet.fragmented && prefix >= header_bytes &&
                           prefix - header_bytes <= UINT16_MAX &&
                           packet.fragment_previous < prefix && packet.original.data &&
                           packet.original.size >= prefix + 8;
        const bool valid =
            shape &&
            (offset || (packet.payload.data && complete_headers(packet.next, packet.payload)));
        const uint64_t layout =
            uint64_t(prefix) << 32 | uint64_t(packet.fragment_previous) << 8 | packet.next;
        fragments::Complete completed;
        const auto result =
            queue_.insert({packet.source, packet.destination, packet.identification},
                          {packet.payload,
                           {packet.original.data, prefix + 8},
                           offset,
                           shape ? UINT16_MAX - (prefix - header_bytes) : 0,
                           layout,
                           unsigned(packet.traffic_class & 3),
                           packet.more_fragments,
                           valid},
                          now, output, completed);
        if (result == Result::complete) {
            auto* assembled = output.entries;
            assembled[packet.fragment_previous] = packet.next;
            write16(assembled + 4, completed.size - header_bytes);
            assembled[1] = uint8_t((assembled[1] & ~0x30) | (completed.ecn << 4));
            size = completed.size;
        }
        return result;
    }
};
}

/*-
 * Copyright (c) 2015 Gleb Smirnoff <glebius@FreeBSD.org>
 * Copyright (c) 2015 Adrian Chadd <adrian@FreeBSD.org>
 * Copyright (c) 1982, 1986, 1988, 1993
 *	The Regents of the University of California.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
// Native ownership adaptation; see third_party/freebsd-net/INTERNET-PORT.md.
#pragma once
#include "wire.hpp"
#include "routes.hpp"
#include "../fragments.hpp"

namespace network::internet {
/** IPv4 fragments are scoped to the admitted attachment and upper protocol.
 * The first fragment establishes the final header length and checksum. */
class Reassembly {
    struct Key {
        Attachment attachment;
        uint32_t source, destination;
        uint16_t id;
        uint8_t protocol;

        bool operator==(const Key&) const = default;

        uint64_t hash(uint64_t seed) const {
            uint64_t out = seed;
            const uint64_t fields[]{attachment.domain, attachment.interface, attachment.generation,
                                    uint64_t(source) << 32 | destination, uint64_t(id) << 8 | protocol};
            for (auto value : fields) {
                out = (out ^ value) * 0x9e3779b185ebca87ull;
                out ^= out >> 32;
            }
            return out;
        }
    };

public:
    static constexpr uint64_t lifetime = 30000000000ull;
    using Result = fragments::Result;

private:
    fragments::Queue<Key, lifetime, 0, 8> queue_;

public:
    explicit Reassembly(FragmentBudget& budget) : queue_(budget) {}

    void seed(uint64_t value) { queue_.seed(value); }
    void clear() { queue_.clear(); }
    uint64_t next_deadline() const { return queue_.deadline(); }
    size_t live() const { return queue_.live(); }

    template<class Expire>
    void tick(uint64_t now, configuration::Buffer<uint8_t>& scratch, Expire expire) {
        queue_.tick(now, scratch, [&](const Key& key, Bytes header, Bytes payload) {
            expire(key.attachment, header, payload);
        });
    }

    Result insert(Attachment attachment, const IPv4& ip, uint64_t now,
                  configuration::Buffer<uint8_t>& output, size_t& size) {
        const bool valid = attachment.valid() && ip.header.data &&
                           ip.header.size >= 20 && ip.header.size <= 60 &&
                           (ip.header.data[0] & 15) * 4u == ip.header.size;
        const size_t header = ip.fragment_offset ? 20 : ip.header.size;
        fragments::Complete completed;
        const auto result = queue_.insert(
            {attachment, ip.source, ip.destination, ip.identification, ip.protocol},
            {ip.payload, ip.header, ip.fragment_offset, valid ? UINT16_MAX - header : 0, 0,
             unsigned(ip.traffic_class & 3), ip.more_fragments, valid}, now, output, completed);
        if (result == Result::complete) {
            auto* packet = output.entries;
            // Keep CE through assembly. The first fragment supplied the header
            // including its options, even when another fragment completed it.
            const size_t header_size = (packet[0] & 15) * 4;
            packet[1] = uint8_t((packet[1] & ~3) | completed.ecn);
            write16(packet + 2, completed.size);
            write16(packet + 6, 0);
            write16(packet + 10, 0);
            write16(packet + 10, checksum({packet, header_size}));
            size = completed.size;
        }
        return result;
    }
};
}

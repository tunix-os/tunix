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

namespace network::internet {
/** Owner-local reassembly. Keys include admitted attachment, never wire-supplied
 * interface identity. Fixed backing bounds both data and fragment metadata.
 * A conflict poisons the key until its original deadline, preventing fragments
 * following an overlap from rebuilding an ambiguous packet. No timer refresh.
 */
template <size_t Slots = 8, size_t Capacity = 8192> class Reassembly {
public:
    static constexpr uint64_t lifetime = 30000000000ull;
    enum class Result { pending, complete, rejected, full };

private:
    struct Entry {
        bool active{}, poisoned{}, first{}, last{};
        Attachment attachment{};
        uint32_t source{}, destination{};
        uint16_t id{}, end{}, highest{}, bytes{}, fragments{};
        uint8_t protocol{}, header_size{}, ecn{};
        uint64_t deadline{};
        uint8_t header[60]{}, data[Capacity]{}, present[(Capacity + 7) / 8]{};
    } entries_[Slots]{};

public:
    uint64_t expired{}, overlaps{}, refused{};

    /** Expiry callback sees the first header+eight bytes only during this call.
     * It may generate rate-limited ICMP; it must not reenter or retain pointers. */
    template <class Expire> void tick(uint64_t now, Expire expire) {
        for (auto& e : entries_)
            if (e.active && now >= e.deadline) {
                if (!e.poisoned && e.first && e.highest >= 8)
                    expire(e.attachment, Bytes{e.header, e.header_size}, Bytes{e.data, 8});
                e.active = false;
                ++expired;
            }
    }

    uint64_t next_deadline() const {
        uint64_t result = UINT64_MAX;
        for (const auto& e : entries_)
            if (e.active && e.deadline < result) result = e.deadline;
        return result;
    }

    void clear() {
        for (auto& e : entries_)
            e.active = false;
    }

    size_t live() const {
        size_t n = 0;
        for (const auto& e : entries_)
            n += e.active;
        return n;
    }

    Result insert(Attachment attachment, const IPv4& ip, uint64_t now, uint8_t* output,
                  size_t output_capacity, size_t& output_size) {
        Entry* entry = nullptr;
        Entry* free = nullptr;
        for (auto& e : entries_) {
            if (!e.active && !free)
                free = &e;
            if (e.active && e.attachment == attachment && e.source == ip.source &&
                e.destination == ip.destination && e.id == ip.identification &&
                e.protocol == ip.protocol)
                entry = &e;
        }
        const size_t end = ip.fragment_offset + ip.payload.size;
        if (!attachment.valid() || end > Capacity - 20 || !ip.payload.size) {
            if (entry)
                entry->poisoned = true;
            ++refused;
            return Result::rejected;
        }
        if (!entry) {
            if (!free) {
                ++refused;
                return Result::full;
            }
            entry = free;
            *entry = {};
            entry->active = true;
            entry->attachment = attachment;
            entry->source = ip.source;
            entry->destination = ip.destination;
            entry->id = ip.identification;
            entry->protocol = ip.protocol;
            entry->deadline = now > UINT64_MAX - lifetime ? UINT64_MAX : now + lifetime;
            entry->ecn = ip.traffic_class & 3;
        }
        auto& e = *entry;
        if (e.poisoned || now >= e.deadline)
            return Result::rejected;
        const auto poison = [&] {
            e.poisoned = true;
            ++refused;
            return Result::rejected;
        };
        // Preserve CE, reject mixing Not-ECT with ECN-capable fragments, as in
        // FreeBSD ip_reass. ECT(0)/ECT(1) mixing is conservatively rejected here.
        const auto ecn = ip.traffic_class & 3;
        if ((!ecn != !e.ecn) || (ecn && e.ecn && ecn != 3 && e.ecn != 3 && ecn != e.ecn))
            return poison();
        if (ecn == 3)
            e.ecn = 3;
        if (++e.fragments > 256 ||
            (e.last && (end > e.end || (ip.more_fragments && end >= e.end))) ||
            (!ip.more_fragments && ((e.last && end != e.end) || end < e.highest)))
            return poison();
        for (size_t i = ip.fragment_offset; i < end; ++i)
            if (e.present[i / 8] & (1u << (i % 8))) {
                ++overlaps;
                return poison();
            }
        for (size_t i = ip.fragment_offset; i < end; ++i)
            e.present[i / 8] |= uint8_t(1u << (i % 8));
        memcpy(e.data + ip.fragment_offset, ip.payload.data, ip.payload.size);
        e.bytes += ip.payload.size;
        if (end > e.highest)
            e.highest = uint16_t(end);
        if (!ip.fragment_offset) {
            e.first = true;
            e.header_size = uint8_t(ip.header.size);
            memcpy(e.header, ip.header.data, ip.header.size);
        }
        if (!ip.more_fragments) {
            e.last = true;
            e.end = uint16_t(end);
        }
        if (!e.first || !e.last || e.bytes != e.end)
            return Result::pending;
        const size_t size = e.header_size + e.end;
        if (size > output_capacity || size > 65535)
            return poison();
        memcpy(output, e.header, e.header_size);
        memcpy(output + e.header_size, e.data, e.end);
        output[1] = uint8_t((output[1] & ~3) | e.ecn);
        write16(output + 2, uint16_t(size));
        write16(output + 6, 0);
        write16(output + 10, 0);
        write16(output + 10, checksum({output, e.header_size}));
        output_size = size;
        e.active = false;
        return Result::complete;
    }
};
}

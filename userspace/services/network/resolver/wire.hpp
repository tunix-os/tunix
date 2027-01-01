/*-
 * SPDX-License-Identifier: (ISC AND BSD-3-Clause)
 *
 * Portions Copyright (C) 2004, 2005, 2008  Internet Systems Consortium, Inc. ("ISC")
 * Portions Copyright (C) 1996, 1997, 1988, 1999, 2001, 2003  Internet Software Consortium.
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND ISC DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS.  IN NO EVENT SHALL ISC BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

/*-
 * Copyright (c) 1985, 1993
 *    The Regents of the University of California.  All rights reserved.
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

/*
 * Portions Copyright (c) 1993 by Digital Equipment Corporation.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies, and that
 * the name of Digital Equipment Corporation not be used in advertising or
 * publicity pertaining to distribution of the document or software without
 * specific, written prior permission.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND DIGITAL EQUIPMENT CORP. DISCLAIMS ALL
 * WARRANTIES WITH REGARD TO THIS SOFTWARE, INCLUDING ALL IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS.   IN NO EVENT SHALL DIGITAL EQUIPMENT
 * CORPORATION BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL
 * DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR
 * PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS
 * ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS
 * SOFTWARE.
 */

#pragma once
#include "name.hpp"

namespace network::resolver {
enum class Type : uint16_t { a = 1, cname = 5, soa = 6, ptr = 12, aaaa = 28, opt = 41 };

struct View {
    const uint8_t* data{};
    size_t size{};
};

inline uint16_t read16(const uint8_t* p) {
    return uint16_t(p[0]) << 8 | p[1];
}

inline uint32_t read32(const uint8_t* p) {
    return uint32_t(read16(p)) << 16 | read16(p + 2);
}

inline void write16(uint8_t* p, unsigned value) {
    p[0] = value >> 8;
    p[1] = value;
}

/** Query identity. ID/source-port entropy and upstream endpoint matching belong
 * to the transaction/transport owner, never to the wire decoder. */
struct Question {
    Name name;
    Type type = Type::a;
    uint16_t id{};
};

/** Encode an ordinary recursive IN question and optional version-zero EDNS.
 * Internal validator questions request DNSSEC data (DO) and disable upstream
 * checking (CD). They can also carry types other than the application set.
 */
inline size_t query(const Question& q, uint8_t* output, size_t capacity, unsigned udp = 1232,
                    bool validation = false) {
    if (!output || (validation && (!udp || !unsigned(q.type))) ||
        (!validation && q.type != Type::a && q.type != Type::aaaa && q.type != Type::ptr &&
         q.type != Type::cname) ||
        (udp && (udp < 512 || udp > 4096)))
        return 0;
    const size_t length = 12 + q.name.size() + 4 + (udp ? 11 : 0);
    if (capacity < length)
        return 0;
    memset(output, 0, length);
    write16(output, q.id);
    write16(output + 2, validation ? 0x0110 : 0x0100);
    write16(output + 4, 1);
    memcpy(output + 12, q.name.data(), q.name.size());
    auto* end = output + 12 + q.name.size();
    write16(end, unsigned(q.type));
    write16(end + 2, 1);
    if (udp) {
        write16(output + 10, 1);
        write16(end + 5, unsigned(Type::opt));
        write16(end + 7, udp);
        if (validation)
            write16(end + 11, 0x8000);
    }
    return length;
}

/** One borrowed RR. Owner and compressed RDATA are interpreted relative to the
 * complete message; neither this view nor its iterator may outlive packet backing
 * or cross an owner boundary without a retained immutable packet reference. */
struct Record {
    Name owner;
    Type type{};
    uint16_t klass{};
    uint32_t ttl{};
    unsigned section{}; ///< 0=answer, 1=authority, 2=additional.
    size_t offset{};
    View data;
};

/** Checked sequential RR iterator, adapted from ns_initparse/ns_parserr's
 * section/extent workflow. Value/cursor publication occurs only on success. */
class Records {
    View packet_;
    size_t offset_{};
    unsigned remaining_[3]{};
    unsigned section_{};

public:
    Records(View packet, size_t offset, unsigned answers, unsigned authority, unsigned additional)
        : packet_(packet), offset_(offset), remaining_{answers, authority, additional} {}

    size_t offset() const {
        return offset_;
    }

    bool done() const {
        return !remaining_[0] && !remaining_[1] && !remaining_[2];
    }

    bool next(Record& result) {
        auto section = section_;
        while (section < 3 && !remaining_[section])
            ++section;
        if (section == 3)
            return false;
        Record prepared;
        size_t at = offset_;
        if (!Name::decode(packet_.data, packet_.size, at, prepared.owner) || packet_.size - at < 10)
            return false;
        prepared.type = Type(read16(packet_.data + at));
        prepared.klass = read16(packet_.data + at + 2);
        prepared.ttl = read32(packet_.data + at + 4);
        const auto length = read16(packet_.data + at + 8);
        at += 10;
        if (length > packet_.size - at)
            return false;
        prepared.offset = at;
        prepared.data = {packet_.data + at, length};
        prepared.section = section;
        --remaining_[section];
        section_ = section;
        offset_ = at + length;
        result = prepared;
        return true;
    }
};

enum class Match { okay, unrelated, malformed, truncated, unsupported };

/** Validated message envelope, not a trusted DNS answer/cache entry.
 * Parsing verifies ID, exact canonical question and IN class before honoring TC.
 * RRset/alias/negative-cache selection is a separate semantic stage. AD is never
 * treated as authentication. The message backing remains borrowed.
 */
struct Response {
    static constexpr size_t maximum_message_bytes = UINT16_MAX;
    View packet;
    size_t answer_offset{};
    unsigned answers{}, authority{}, additional{}, rcode{};
    bool authoritative{}, authenticated_bit{};
    Question question; ///< Exact canonical question bound during successful parsing.

    unsigned record_count() const {
        return answers + authority + additional;
    }

    // Even an empty RR uses a root label and ten bytes of fixed fields.
    bool records_fit() const {
        return packet.size <= maximum_message_bytes && answer_offset <= packet.size &&
               record_count() <= (packet.size - answer_offset) / 11;
    }

    Records records() const {
        return {packet, answer_offset, answers, authority, additional};
    }

    /// Decode a name-valued RDATA without allowing its encoded extent to escape the RR.
    bool name_data(const Record& r, Name& name) const {
        size_t at = r.offset;
        Name prepared;
        if (r.data.size > packet.size || at > packet.size - r.data.size ||
            !Name::decode(packet.data, packet.size, at, prepared) || at != r.offset + r.data.size)
            return false;
        name = prepared;
        return true;
    }

    /** SOA negative TTL is the minimum of RR TTL and SOA.MINIMUM.
     * Selecting an applicable enclosing SOA belongs to the semantic cache layer. */
    bool soa_ttl(const Record& r, uint32_t& ttl) const {
        if (r.type != Type::soa || r.klass != 1 || r.offset > packet.size ||
            r.data.size > packet.size - r.offset)
            return false;
        size_t at = r.offset;
        const auto end = at + r.data.size;
        Name first, second;
        if (!Name::decode(packet.data, packet.size, at, first) || at > end ||
            !Name::decode(packet.data, packet.size, at, second) || at > end || end - at != 20)
            return false;
        const auto minimum = read32(packet.data + at + 16);
        // RFC 2181: a received TTL with its high bit set is treated as zero.
        const auto rr_ttl = r.ttl & 0x80000000u ? 0 : r.ttl;
        ttl = rr_ttl < minimum ? rr_ttl : minimum;
        return true;
    }

    static Match parse(View packet, const Question& question, Response& result) {
        if (!packet.data || packet.size < 12 || packet.size > maximum_message_bytes)
            return Match::malformed;
        const auto* p = packet.data;
        if (read16(p) != question.id)
            return Match::unrelated;
        const auto flags = read16(p + 2);
        if (!(flags & 0x8000) || (flags & 0x7840) || read16(p + 4) != 1)
            return Match::malformed;
        Name name;
        size_t at = 12;
        if (!Name::decode(p, packet.size, at, name) || packet.size - at < 4)
            return Match::malformed;
        if (name != question.name || read16(p + at) != unsigned(question.type) ||
            read16(p + at + 2) != 1)
            return Match::unrelated;
        at += 4;
        // UDP TC may leave incomplete RRs; validate identity before requesting TCP.
        if (flags & 0x0200)
            return Match::truncated;
        Response prepared{packet,
                          at,
                          read16(p + 6),
                          read16(p + 8),
                          read16(p + 10),
                          unsigned(flags & 15),
                          bool(flags & 0x0400),
                          bool(flags & 0x0020),
                          question};
        if (!prepared.records_fit())
            return Match::malformed;
        auto records = prepared.records();
        bool opt = false;
        while (!records.done()) {
            Record r;
            if (!records.next(r))
                return Match::malformed;
            if (r.type == Type::opt) {
                if (opt || r.section != 2 || !r.owner.root())
                    return Match::malformed;
                opt = true;
                if ((r.ttl >> 16) & 255)
                    return Match::unsupported;
                prepared.rcode |= (r.ttl >> 24) << 4;
                size_t pos = 0;
                while (pos < r.data.size) {
                    if (r.data.size - pos < 4)
                        return Match::malformed;
                    const auto length = read16(r.data.data + pos + 2);
                    pos += 4;
                    if (length > r.data.size - pos)
                        return Match::malformed;
                    pos += length;
                }
            } else if (r.klass == 1) {
                Name target;
                uint32_t ttl;
                if ((r.type == Type::a && r.data.size != 4) ||
                    (r.type == Type::aaaa && r.data.size != 16) ||
                    ((r.type == Type::cname || r.type == Type::ptr) &&
                     !prepared.name_data(r, target)) ||
                    (r.type == Type::soa && !prepared.soa_ttl(r, ttl)))
                    return Match::malformed;
            }
        }
        if (records.offset() != packet.size)
            return Match::malformed;
        result = prepared;
        return Match::okay;
    }
};
}

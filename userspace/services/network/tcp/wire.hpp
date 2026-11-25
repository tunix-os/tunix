/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 1982, 1986, 1988, 1990, 1993, 1994, 1995
 *	The Regents of the University of California.  All rights reserved.
 * Copyright (c) 2007-2008,2010
 *	Swinburne University of Technology, Melbourne, Australia.
 * Copyright (c) 2009-2010 Lawrence Stewart <lstewart@freebsd.org>
 * Copyright (c) 2010 The FreeBSD Foundation
 * Copyright (c) 2010-2011 Juniper Networks, Inc.
 * All rights reserved.
 *
 * Portions of this software were developed at the Centre for Advanced Internet
 * Architectures, Swinburne University of Technology, by Lawrence Stewart,
 * James Healy and David Hayes, made possible in part by a grant from the Cisco
 * University Research Program Fund at Community Foundation Silicon Valley.
 *
 * Portions of this software were developed at the Centre for Advanced
 * Internet Architectures, Swinburne University of Technology, Melbourne,
 * Australia by David Hayes under sponsorship from the FreeBSD Foundation.
 *
 * Portions of this software were developed by Robert N. M. Watson under
 * contract to Juniper Networks, Inc.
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

// Native adaptation of tcp_input/tcp_dooptions; see TCP-PORT.md.
#pragma once
#include "../internet/wire.hpp"
#include "../ipv6/wire.hpp"
#include "sequence.hpp"

namespace network::tcp {
using internet::Bytes;
using internet::Decode;
using internet::read16;
using internet::read32;
using internet::write16;
using internet::write32;

enum Flag : uint8_t {
    fin = 1,
    syn = 2,
    rst = 4,
    push = 8,
    ack = 16,
    urgent = 32,
    ece = 64,
    cwr = 128
};

/** Decoded SACK edges are untrusted values, not permission to free retransmit
 * storage. The connection owner must intersect them with retained send state. */
struct Sack {
    uint32_t first{}, last{};
};

/** Fixed metadata copied from a borrowed header. Negotiation-only options are
 * recognized on SYN, and SACK blocks only off SYN, as in FreeBSD tcp_dooptions.
 * A malformed option tail stops option parsing, preserving earlier valid ones;
 * malformed known-option lengths are ignored. Neither case drops valid data.
 */
struct Options {
    bool has_mss{}, has_scale{}, has_timestamp{}, sack_permitted{}, malformed_tail{};
    uint16_t mss{};
    uint8_t scale{}, sacks{};
    uint32_t timestamp{}, echo{};
    Sack blocks[4]{};
};

inline Options options(Bytes bytes, uint8_t flags) {
    Options out;
    for (size_t offset = 0; offset < bytes.size;) {
        const auto* p = bytes.data + offset;
        const auto kind = p[0];
        if (!kind)
            break;
        if (kind == 1) {
            ++offset;
            continue;
        }
        if (bytes.size - offset < 2 || p[1] < 2 || p[1] > bytes.size - offset) {
            out.malformed_tail = true;
            break;
        }
        const auto size = p[1];
        switch (kind) {
        case 2:
            if (size == 4 && (flags & syn)) {
                out.has_mss = true;
                out.mss = read16(p + 2);
            }
            break;
        case 3:
            if (size == 3 && (flags & syn)) {
                out.has_scale = true;
                out.scale = p[2] < 14 ? p[2] : 14;
            }
            break;
        case 4:
            if (size == 2 && (flags & syn))
                out.sack_permitted = true;
            break;
        case 5:
            if (size > 2 && (size - 2) % 8 == 0 && !(flags & syn) && (size - 2) / 8 <= 4) {
                out.sacks = (size - 2) / 8;
                for (unsigned i = 0; i < out.sacks; ++i)
                    out.blocks[i] = {read32(p + 2 + i * 8), read32(p + 6 + i * 8)};
            }
            break;
        case 8:
            if (size == 10) {
                out.has_timestamp = true;
                out.timestamp = read32(p + 2);
                out.echo = read32(p + 6);
            }
            break;
        default:
            break; // Unknown, well-framed options do not negotiate capabilities.
        }
        offset += size;
    }
    return out;
}

struct Header {
    uint16_t source{}, destination{};
    uint32_t sequence{}, acknowledgement{};
    uint16_t window{}, urgent_pointer{};
    uint8_t flags{};
};

/** Borrowed payload is valid only while the private input packet is pinned.
 * SYN/FIN consume sequence space even when the payload is empty. No decoder
 * result authorizes a state transition, reset, window update or ACK advancement. */
struct Segment {
    Header header;
    Options options;
    uint8_t reserved{};
    Bytes payload;

    uint32_t sequence_length() const {
        return uint32_t(payload.size) + bool(header.flags & syn) + bool(header.flags & fin);
    }
};

inline uint16_t checksum(uint32_t source, uint32_t destination, Bytes bytes) {
    uint8_t pseudo[12]{};
    write32(pseudo, source);
    write32(pseudo + 4, destination);
    pseudo[9] = 6;
    write16(pseudo + 10, uint16_t(bytes.size));
    internet::Checksum sum;
    sum.add({pseudo, sizeof(pseudo)});
    sum.add(bytes);
    return sum.value();
}

/** Adapted fixed-header admission from FreeBSD tcp_input. The IPv4 owner has
 * already checked addresses, IP length/checksum and completed reassembly. Unlike
 * UDP, TCP has no checksum-disabled value. Failure leaves output unchanged. */
inline Decode decode_segment(Bytes payload, Segment& output) {
    if (payload.size < 20 || !payload.data)
        return Decode::truncated;
    if (payload.size > 65535)
        return Decode::malformed;
    const auto* p = payload.data;
    const size_t header_size = (p[12] >> 4) * 4;
    if (header_size < 20 || header_size > payload.size)
        return Decode::malformed;
    Segment segment;
    segment.header = {read16(p), read16(p + 2), read32(p + 4), read32(p + 8),
                      read16(p + 14), read16(p + 18), p[13]};
    segment.reserved = p[12] & 15;
    segment.options = options({p + 20, header_size - 20}, p[13]);
    segment.payload = {p + header_size, payload.size - header_size};
    output = segment;
    return Decode::okay;
}

inline Decode decode(const internet::IPv4& ip, Segment& output) {
    if (ip.protocol != 6) return Decode::unsupported;
    if (ip.more_fragments || ip.fragment_offset) return Decode::fragment;
    if (ip.payload.size > 65515) return Decode::malformed;
    Segment segment;
    const auto result = decode_segment(ip.payload, segment);
    if (result != Decode::okay) return result;
    if (checksum(ip.source, ip.destination, ip.payload)) return Decode::checksum;
    output = segment;
    return Decode::okay;
}

inline uint16_t checksum(ipv6::Address source, ipv6::Address destination, Bytes bytes) {
    return ipv6::checksum(source, destination, 6, bytes);
}

inline Decode decode(const ipv6::Packet& ip, Segment& output) {
    if (ip.next != 6) return Decode::unsupported;
    if (ip.more_fragments || ip.fragment_offset) return Decode::fragment;
    Segment segment;
    const auto result = decode_segment(ip.payload, segment);
    if (result != Decode::okay) return result;
    if (checksum(ip.source, ip.destination, ip.payload)) return Decode::checksum;
    output = segment;
    return Decode::okay;
}

/** Build a complete checked segment from typed options. Output and inputs must
 * not overlap. All validation and option construction precede output mutation.
 * Caller retains retransmission bytes separately from NIC completion leases. */
template <class Address> inline size_t encode(Address source, Address destination, const Header& h, const Options& o,
                     Bytes payload, uint8_t* output, size_t capacity, bool hardware_checksum = false) {
    if (!output || (payload.size && !payload.data) || payload.size > 65495 || o.sacks > 4 ||
        (o.has_scale && o.scale > 14) ||
        (!(h.flags & syn) && (o.has_mss || o.has_scale || o.sack_permitted)) ||
        ((h.flags & syn) && o.sacks) || o.malformed_tail)
        return 0;
    uint8_t opt[40]{};
    size_t count = 0;
    if (o.has_mss) {
        opt[count++] = 2;
        opt[count++] = 4;
        write16(opt + count, o.mss);
        count += 2;
    }
    if (o.has_scale) {
        opt[count++] = 3;
        opt[count++] = 3;
        opt[count++] = o.scale;
    }
    if (o.sack_permitted) {
        opt[count++] = 4;
        opt[count++] = 2;
    }
    if (o.has_timestamp) {
        opt[count++] = 8;
        opt[count++] = 10;
        write32(opt + count, o.timestamp);
        write32(opt + count + 4, o.echo);
        count += 8;
    }
    if (o.sacks) {
        const size_t size = 2 + o.sacks * 8;
        if (size > sizeof(opt) - count)
            return 0;
        opt[count++] = 5;
        opt[count++] = uint8_t(size);
        for (unsigned i = 0; i < o.sacks; ++i) {
            if (!before(o.blocks[i].first, o.blocks[i].last))
                return 0;
            write32(opt + count, o.blocks[i].first);
            write32(opt + count + 4, o.blocks[i].last);
            count += 8;
        }
    }
    count = (count + 3) & ~size_t(3); // EOL plus zero padding to data-offset alignment.
    const auto header = 20 + count;
    if (payload.size > 65515 - header || capacity < header + payload.size)
        return 0;
    memset(output, 0, header);
    write16(output, h.source);
    write16(output + 2, h.destination);
    write32(output + 4, h.sequence);
    write32(output + 8, h.acknowledgement);
    output[12] = uint8_t(header / 4) << 4;
    output[13] = h.flags;
    write16(output + 14, h.window);
    write16(output + 18, h.urgent_pointer);
    memcpy(output + 20, opt, count);
    if (payload.size)
        memcpy(output + header, payload.data, payload.size);
    const auto total = header + payload.size;
    if (!hardware_checksum) write16(output + 16, checksum(source, destination, {output, total}));
    return total;
}
}

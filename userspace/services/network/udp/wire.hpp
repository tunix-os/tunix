/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 1982, 1986, 1988, 1990, 1993, 1995
 *	The Regents of the University of California.
 * Copyright (c) 2008 Robert N. M. Watson
 * Copyright (c) 2010-2011 Juniper Networks, Inc.
 * Copyright (c) 2014 Kevin Lo
 * All rights reserved.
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
// Native UDP input adaptation; see third_party/freebsd-net/INTERNET-PORT.md.
#pragma once
#include "../internet/wire.hpp"

namespace network::udp {
using internet::Bytes;

struct Datagram {
    uint16_t source{}, destination{};
    Bytes payload{};
};

/** RFC 768 pseudoheader, using IP address numbers in network-significance order.
 * The caller owns immutable private bytes. Zero on verification means valid;
 * a generated zero is encoded as 0xffff, never as checksum-disabled. */
inline uint16_t checksum(uint32_t source, uint32_t destination, Bytes bytes) {
    uint8_t pseudo[12]{};
    internet::write32(pseudo, source);
    internet::write32(pseudo + 4, destination);
    pseudo[9] = 17;
    internet::write16(pseudo + 10, uint16_t(bytes.size));
    internet::Checksum sum;
    sum.add({pseudo, sizeof(pseudo)});
    sum.add(bytes);
    return sum.value();
}

/** FreeBSD udp_input validation adapted to private byte views: destination port
 * zero fails, UDP length trims IP padding, and an IPv4 zero checksum is allowed.
 * No UDP-Lite/offload/multicast shortcuts. Failure leaves output unchanged. */
inline bool decode(const internet::IPv4& ip, Datagram& output) {
    if (ip.protocol != 17 || ip.more_fragments || ip.fragment_offset || ip.payload.size < 8)
        return false;
    const auto* p = ip.payload.data;
    const auto length = internet::read16(p + 4);
    if (!internet::read16(p + 2) || length < 8 || length > ip.payload.size ||
        (internet::read16(p + 6) && checksum(ip.source, ip.destination, {p, length})))
        return false;
    output = {internet::read16(p), internet::read16(p + 2), {p + 8, size_t(length - 8)}};
    return true;
}

/** Writes one complete datagram or returns zero without touching output. */
inline size_t encode(uint32_t source, uint32_t destination, uint16_t source_port,
                     uint16_t destination_port, Bytes payload, uint8_t* output, size_t capacity) {
    if (!output || !destination_port || payload.size > 65527 || capacity < payload.size + 8 ||
        (payload.size && !payload.data))
        return 0;
    internet::write16(output, source_port);
    internet::write16(output + 2, destination_port);
    internet::write16(output + 4, uint16_t(payload.size + 8));
    internet::write16(output + 6, 0);
    if (payload.size)
        memcpy(output + 8, payload.data, payload.size);
    const auto value = checksum(source, destination, {output, payload.size + 8});
    internet::write16(output + 6, value ? value : uint16_t(0xffff));
    return payload.size + 8;
}
}

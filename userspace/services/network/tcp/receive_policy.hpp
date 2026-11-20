/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 1982, 1986, 1988, 1993
 *	The Regents of the University of California.
 * Copyright (c) 2006-2007 Robert N. M. Watson
 * Copyright (c) 2010-2011 Juniper Networks, Inc.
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

#pragma once
#include "sequence.hpp"

namespace network::tcp {
// Linux desktop autotuning default and RFC 7323's largest wire credit.
inline constexpr unsigned default_receive_ceiling = 32u << 20;
inline constexpr unsigned wire_receive_ceiling = 65535u << 14;

/** Frozen handshake policy, independent of currently funded storage.
 * The initial raw SYN window fits 16 bits; ceiling selects the smallest scale
 * covering future growth, following FreeBSD tcp_usrreq request_r_scale. The
 * maximum encodable credit stays below half the modular sequence space. */
struct ReceivePolicy {
    unsigned initial = 32768;
    unsigned ceiling = 65535;
    unsigned target{}; // Zero selects initial; nonzero may grow after handshake.
    bool automatic{}, manual{};

    bool valid() const {
        return initial && initial <= 65535 && ceiling >= initial &&
               ceiling <= wire_receive_ceiling &&
               (!target || (target >= initial && target <= ceiling)) && initial >= (1u << scale());
    }

    uint8_t scale() const {
        uint8_t value = 0;
        while (value < 14 && (65535u << value) < ceiling)
            ++value;
        return value;
    }
};
}

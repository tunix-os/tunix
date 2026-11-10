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

#pragma once
#include <stdint.h>

namespace network::tcp {
/** Native tcp_autorcvbuf recommendation, not an allocation or credit grant.
 * FreeBSD counts ordered stream bytes over half an SRTT and recommends 1.5x
 * growth above 3/8 utilization. A successful ACK output starts each interval,
 * as tcp_output.c does for rfbuf_ts. Unknown RTT never manufactures an estimate.
 * The owner must separately admit funding before publishing any larger window.
 * Unlike upstream's TODO, require application progress within the interval so
 * an unread stream cannot grow merely by filling its existing receive buffer.
 */
class ReceiveAutotune {
    uint64_t started_{}, bytes_{}, consumed_at_start_{};
    bool armed_{};

public:
    void reset() { armed_ = false; bytes_ = 0; }

    void output(uint64_t now, uint64_t consumed) {
        if (!armed_) {
            started_ = now;
            consumed_at_start_ = consumed;
            armed_ = true;
        }
    }

    /// Called only for newly accepted, ordered bytes, never duplicate wire data.
    unsigned input(uint64_t now, uint64_t srtt, unsigned accepted, unsigned high,
                   unsigned maximum, uint64_t consumed) {
        if (!armed_ || !srtt) return 0;
        if (now >= started_ && now - started_ > srtt / 2) {
            const bool grow = bytes_ > (high / 2) / 4 * 3 && consumed != consumed_at_start_ &&
                              high < maximum;
            reset();
            if (!grow) return 0;
            const uint64_t target = uint64_t(high) + high / 2;
            return target < maximum ? unsigned(target) : maximum;
        }
        bytes_ = accepted > UINT64_MAX - bytes_ ? UINT64_MAX : bytes_ + accepted;
        return 0;
    }
};
}

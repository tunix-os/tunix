/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 1982, 1986, 1988, 1990, 1993, 1994, 1995
 *	The Regents of the University of California.
 * Copyright (c) 2007-2008,2010,2014
 *	Swinburne University of Technology, Melbourne, Australia.
 * Copyright (c) 2009-2010 Lawrence Stewart <lstewart@freebsd.org>
 * Copyright (c) 2010 The FreeBSD Foundation
 * All rights reserved.
 *
 * This software was developed at the Centre for Advanced Internet
 * Architectures, Swinburne University of Technology, by Lawrence Stewart, James
 * Healy and David Hayes, made possible in part by a grant from the Cisco
 * University Research Program Fund at Community Foundation Silicon Valley.
 *
 * Portions of this software were developed at the Centre for Advanced
 * Internet Architectures, Swinburne University of Technology, Melbourne,
 * Australia by David Hayes under sponsorship from the FreeBSD Foundation.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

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

// Native timer/NewReno adaptation; see third_party/freebsd-net/TCP-PORT.md.
#pragma once
#include "sequence.hpp"

namespace network::tcp {
constexpr uint64_t second = 1000000000ull;

constexpr uint64_t deadline(uint64_t now, uint64_t delta) {
    return delta < UINT64_MAX - now ? now + delta : UINT64_MAX;
}

/** FreeBSD/RFC RTT smoothing in nanoseconds rather than scheduler ticks.
 * The connection supplies only unambiguous (never retransmitted) samples.
 * Backoff is separate from the estimate and resets on forward ACK progress. */
class Rto {
    uint64_t srtt_{}, variation_{}, base_ = second;
    unsigned shift_{};

public:
    void sample(uint64_t elapsed) {
        if (!elapsed)
            elapsed = 1;
        if (elapsed > 64 * second)
            elapsed = 64 * second;
        if (!srtt_) {
            srtt_ = elapsed;
            variation_ = elapsed / 2;
        } else {
            const auto difference = srtt_ > elapsed ? srtt_ - elapsed : elapsed - srtt_;
            variation_ = (3 * variation_ + difference) / 4;
            srtt_ = (7 * srtt_ + elapsed) / 8;
        }
        const auto spread = 4 * variation_ > 1000000 ? 4 * variation_ : 1000000;
        base_ = srtt_ + spread;
        if (base_ < second / 5)
            base_ = second / 5;
        if (base_ > 64 * second)
            base_ = 64 * second;
        shift_ = 0;
    }

    void progress() {
        shift_ = 0;
    }

    void backoff() {
        if (shift_ < 9)
            ++shift_;
    }

    uint64_t smoothed() const { return srtt_; }

    uint64_t interval() const {
        const auto value = base_ << shift_;
        return value < 64 * second ? value : 64 * second;
    }

    unsigned retries() const {
        return shift_;
    }
};

/** Owner-local NewReno congestion state, adapted from cc_newreno plus the
 * non-SACK partial-ACK recovery in tcp_input. ABC uses acknowledged bytes;
 * repeated duplicate ACKs do not manufacture cumulative progress. HyStart,
 * ECN/ABE and alternative congestion modules are not enabled in this profile. */
class NewReno {
    uint32_t mss_ = 536, cwnd_ = 5360, threshold_ = 65535, recovery_end_{}, credit_{};
    unsigned duplicate_{};
    bool recovering_{};

    static uint32_t min(uint32_t a, uint32_t b) {
        return a < b ? a : b;
    }

    static uint32_t max(uint32_t a, uint32_t b) {
        return a > b ? a : b;
    }

public:
    void initialize(uint32_t mss) {
        if (mss < 64)
            mss = 64;
        if (mss > 1460)
            mss = 1460;
        mss_ = mss;
        cwnd_ = min(10 * mss, max(2 * mss, 14600));
        threshold_ = 65535;
        credit_ = duplicate_ = 0;
        recovering_ = false;
    }

    uint32_t window() const {
        return cwnd_;
    }

    uint32_t threshold() const {
        return threshold_;
    }

    bool recovering() const {
        return recovering_;
    }

    bool duplicate(uint32_t maximum, uint32_t flight) {
        if (duplicate_ < 3)
            ++duplicate_;
        if (duplicate_ == 3 && !recovering_) {
            threshold_ = max(2 * mss_, (min(cwnd_, flight) / (2 * mss_)) * mss_);
            recovery_end_ = maximum;
            recovering_ = true;
            cwnd_ = threshold_ + 3 * mss_;
            return true;
        }
        if (recovering_ && cwnd_ < 65535 - mss_)
            cwnd_ += mss_;
        return false;
    }

    /** true requests the next missing segment after a NewReno partial ACK. */
    bool acknowledged(uint32_t ack, uint32_t bytes, bool limited) {
        duplicate_ = 0;
        if (recovering_) {
            if (before(ack, recovery_end_)) {
                cwnd_ = max(mss_, cwnd_ > bytes ? cwnd_ - bytes : mss_);
                if (bytes >= mss_ && cwnd_ < 65535 - mss_)
                    cwnd_ += mss_;
                return true;
            }
            recovering_ = false;
            cwnd_ = threshold_;
            credit_ = 0;
        } else if (limited) {
            if (cwnd_ <= threshold_)
                cwnd_ += min(bytes, 2 * mss_);
            else {
                credit_ += bytes;
                if (credit_ >= cwnd_) {
                    credit_ -= cwnd_;
                    cwnd_ += mss_;
                }
            }
            if (cwnd_ > 65535)
                cwnd_ = 65535;
        }
        return false;
    }

    void timeout(uint32_t flight, uint32_t peer_window, bool first) {
        if (first)
            threshold_ = max(2 * mss_, (min(flight, peer_window) / (2 * mss_)) * mss_);
        cwnd_ = mss_;
        duplicate_ = credit_ = 0;
        recovering_ = false;
    }
};
}

/*-
 * SPDX-License-Identifier: (ISC AND BSD-3-Clause)
 *
 * Portions Copyright (C) 2004-2009  Internet Systems Consortium, Inc. ("ISC")
 * Portions Copyright (C) 1996-2003  Internet Software Consortium.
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

/*
 * Copyright (c) 1985, 1989, 1993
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
#include "../configuration/shared_array.hpp"
#include "../ip_address.hpp"
#include "wire.hpp"

namespace network::resolver {
/** Private upstream identity. IPv4 numbers use network significance; IPv6 uses
 * wire octets. Link/generation constrain routing, not configuration authority.
 */
struct Server {
    uint32_t address{};
    uint16_t port = 53;
    uint64_t link{}, generation{};
    uint32_t learned_source{}; ///< DHCP servers remain bound to the lease's address.
    network::ipv6::Address address6{}, learned_source6{};
    bool ipv6{};
    configuration::SharedArray<uint8_t> https{}; ///< Immutable per-upstream DoH URL.

    bool valid() const {
        const bool ip = ipv6 ? !address && address6.unicast() && (!address6.link_local() || link)
                             : address && (address >> 24) && (address >> 24) < 224;
        return ip && port && bool(link) == bool(generation) && link <= UINT32_MAX;
    }

    bool operator==(const Server& other) const {
        return address == other.address && port == other.port && link == other.link &&
               generation == other.generation && learned_source == other.learned_source &&
               ipv6 == other.ipv6 && address6 == other.address6 &&
               learned_source6 == other.learned_source6 && https.size() == other.https.size() &&
               (https.begin() == other.https.begin() ||
                !memcmp(https.begin(), other.https.begin(), https.size()));
    }
};

enum class Transport { udp, tcp };
enum class Submission { accepted, blocked, failed };
enum class Resolution { answer, timeout, server_failure, capacity, cancelled, stopped };
enum class Input { ignored, malformed, advanced, completed };
enum class Acceptance { accept, next_server, capacity };

/** Private owner-routed value identity. The enclosing shard supplies a nonzero,
 * nonrecycled request ID; attempt numbers never wrap. Backends route by owning
 * shard/provider incarnation as well, and must never retain a Transaction pointer.
 */
struct Attempt {
    uint64_t request{};
    uint32_t serial{};

    bool operator==(const Attempt& other) const {
        return request == other.request && serial == other.serial;
    }
};

/** Snapshotted per-transaction policy; nanosecond intervals use monotonic time.
 * Native policy snapshots expose these defaults. Admission validates complete
 * replacements without changing already admitted transaction policy.
 */
struct RetryPolicy {
    uint64_t timeout_ns = 5000000000ull;
    uint64_t retry_ns = 500000000ull;
    uint64_t retry_cap_ns = 2000000000ull;
    uint64_t backpressure_ns = 10000000ull;
    unsigned rounds = 3;
    unsigned udp_payload = 1232; // Zero explicitly disables EDNS.

    bool valid() const {
        return timeout_ns && timeout_ns <= 60000000000ull && retry_ns && retry_ns <= retry_cap_ns &&
               retry_cap_ns <= timeout_ns && backpressure_ns && backpressure_ns <= retry_ns &&
               rounds && rounds <= 5 &&
               (!udp_payload || (udp_payload >= 512 && udp_payload <= 4096));
    }
};

/** One asynchronous, nonreentrant DNS transaction, adapting res_send's server
 * iteration, exponential retry, EDNS rejection and UDP-TC-to-TCP workflows.
 *
 * Io::start(Attempt, Transport, Server, View) is nonblocking and must copy query
 * bytes before returning. Accepted transfers transport lifetime to Io; blocked
 * or failed retains no query pointer/transport handle. Every accepted attempt
 * gets exactly one Io::stop(Attempt), which cancels logically but does not prove
 * socket/DMA retirement. Late events contain value identities only and are ignored.
 *
 * Io::classify(Response) consumes semantic input before terminal publication and
 * returns accept, next_server or capacity. It must not retain packet views.
 * Io::complete(request, Resolution, const Response*) consumes borrowed answer
 * views synchronously, with prepaid completion capacity. It must not retain them
 * or reenter/destroy this object before the calling method returns. The owner supplies a CSPRNG-compatible uint32_t random()
 * for IDs/jitter; source-port entropy and actual server/port matching belong to Io.
 * The caller must cancel/stop before destroying an active transaction.
 */
class Transaction {
    enum class Phase { unused, ready, waiting, done } phase_ = Phase::unused;
    Question question_;
    struct Peer {
        Server server;
        bool no_edns = false;
    };
    configuration::Buffer<Peer> servers_;
    RetryPolicy policy_;
    Attempt attempt_;
    size_t server_{};
    unsigned round_{};
    Transport transport_ = Transport::udp;
    Resolution last_failure_ = Resolution::timeout;
    uint64_t deadline_{}, attempt_deadline_{}, blocked_until_{}, interval_{};
    bool prepared_{}, accepted_{};

    static uint64_t add(uint64_t now, uint64_t duration) {
        return duration >= UINT64_MAX - now ? UINT64_MAX - 1 : now + duration;
    }

    uint64_t bounded(uint64_t now, uint64_t duration) const {
        const auto value = add(now, duration);
        return value < deadline_ ? value : deadline_;
    }

    bool edns() const {
        return policy_.udp_payload && !servers_[server_].no_edns;
    }

    template <class Io> void retire(Io& io) {
        if (accepted_) {
            accepted_ = false;
            io.stop(attempt_);
        }
    }

    template <class Io> void finish(Resolution result, Io& io, const Response* response = nullptr) {
        phase_ = Phase::done;
        // Consume the borrowed packet before stop can retire backend RX storage.
        // Completion publication cannot reenter/destroy this owner object.
        io.complete(attempt_.request, result, response);
        retire(io);
    }

    template <class Io> void retry_same(Transport transport, Io& io) {
        retire(io);
        transport_ = transport;
        prepared_ = false;
        blocked_until_ = 0;
        phase_ = Phase::ready;
    }

    template <class Io> void advance(Resolution failure, Io& io) {
        last_failure_ = failure;
        retire(io);
        if (++server_ == servers_.count) {
            server_ = 0;
            if (++round_ == policy_.rounds) {
                finish(last_failure_, io);
                return;
            }
        }
        transport_ = Transport::udp;
        prepared_ = false;
        blocked_until_ = 0;
        phase_ = Phase::ready;
    }

public:
    Transaction() = default;
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;

    /** Admit immutable policy/servers without publishing transport work.
     * Failed admission leaves the object unused. ID entropy is drawn only when
     * preparing an attempt, never from an application-supplied question ID.
     */
    bool begin(uint64_t request, const Name& name, Type type, const Server* servers, size_t count,
               const RetryPolicy& policy, uint64_t now, uint64_t caller_deadline = UINT64_MAX) {
        if (phase_ != Phase::unused || !request || !servers || !count ||
            !policy.valid() || now == UINT64_MAX || caller_deadline <= now ||
            (type != Type::a && type != Type::aaaa && type != Type::ptr && type != Type::cname))
            return false;
        for (size_t i = 0; i < count; ++i) {
            if (!servers[i].valid())
                return false;
            for (size_t j = 0; j < i; ++j)
                if (servers[i] == servers[j])
                    return false;
        }
        const auto expiry = add(now, policy.timeout_ns);
        if (expiry <= now || !servers_.reserve(count))
            return false;
        question_.name = name;
        question_.type = type;
        for (size_t i = 0; i < count; ++i)
            servers_.append({servers[i]});
        policy_ = policy;
        attempt_.request = request;
        deadline_ = expiry;
        if (caller_deadline < deadline_)
            deadline_ = caller_deadline;
        phase_ = Phase::ready;
        return true;
    }

    bool done() const {
        return phase_ == Phase::done;
    }

    /// Zero is runnable local work; UINT64_MAX means no outstanding transaction.
    uint64_t next_deadline() const {
        if (phase_ == Phase::unused || phase_ == Phase::done)
            return UINT64_MAX;
        if (phase_ == Phase::waiting)
            return attempt_deadline_;
        return blocked_until_; // Clamped to the absolute deadline when blocked.
    }

    /** One bounded owner turn: at most one submission and no blocking waits. */
    template <class Io, class Random> void drive(uint64_t now, Io& io, Random& random) {
        if (phase_ == Phase::unused || phase_ == Phase::done)
            return;
        if (now >= deadline_) {
            finish(Resolution::timeout, io);
            return;
        }
        if (phase_ == Phase::waiting) {
            if (now >= attempt_deadline_)
                advance(Resolution::timeout, io);
            return;
        }
        if (now < blocked_until_)
            return;
        if (!prepared_) {
            if (attempt_.serial == UINT32_MAX) {
                finish(Resolution::capacity, io);
                return;
            }
            ++attempt_.serial;
            question_.id = uint16_t(random());
            uint64_t base = policy_.retry_ns;
            for (unsigned i = 0; i < round_; ++i)
                base = base > policy_.retry_cap_ns / 2 ? policy_.retry_cap_ns : base * 2;
            if (base > policy_.retry_cap_ns)
                base = policy_.retry_cap_ns;
            const uint64_t jitter = uint64_t(random()) % (base / 4 + 1);
            interval_ = add(base, jitter);
            if (interval_ > policy_.retry_cap_ns)
                interval_ = policy_.retry_cap_ns;
            prepared_ = true;
        }
        uint8_t bytes[282];
        const auto size = query(question_, bytes, sizeof(bytes), edns() ? policy_.udp_payload : 0);
        if (!size) {
            finish(Resolution::capacity, io);
            return;
        }
        switch (io.start(attempt_, transport_, servers_[server_].server, View{bytes, size})) {
        case Submission::accepted:
            accepted_ = true;
            phase_ = Phase::waiting;
            attempt_deadline_ = bounded(now, interval_);
            blocked_until_ = 0;
            break;
        case Submission::blocked:
            blocked_until_ = bounded(now, policy_.backpressure_ns);
            break;
        case Submission::failed:
            advance(Resolution::server_failure, io);
            break;
        }
    }

    /** A backend credit notification can retry before the bounded backoff timer. */
    void writable(Attempt key) {
        if (phase_ == Phase::ready && prepared_ && key == attempt_)
            blocked_until_ = 0;
    }

    template <class Io> bool failed(Attempt key, uint64_t now, Io& io) {
        if (phase_ != Phase::waiting || !(key == attempt_))
            return false;
        if (now >= deadline_)
            finish(Resolution::timeout, io);
        else
            advance(Resolution::server_failure, io);
        return true;
    }

    /** Packet/stream callback; wrong server, scope, attempt or transport is inert.
     * Questionless FORMERR is only an EDNS downgrade hint, never an answer.
     * No callback after the absolute deadline can complete a successful lookup.
     */
    template <class Io>
    Input receive(Attempt key, Transport transport, const Server& from, View packet, uint64_t now,
                  Io& io) {
        if (phase_ != Phase::waiting || !(key == attempt_) || transport != transport_ ||
            !(from == servers_[server_].server))
            return Input::ignored;
        if (now >= deadline_) {
            finish(Resolution::timeout, io);
            return Input::completed;
        }
        if (packet.data && packet.size == 12 && read16(packet.data) == question_.id &&
            (read16(packet.data + 2) & 0xf84f) == 0x8001 && !read16(packet.data + 4) &&
            !read16(packet.data + 6) && !read16(packet.data + 8) && !read16(packet.data + 10)) {
            if (edns()) {
                servers_[server_].no_edns = true;
                retry_same(transport_, io);
            } else
                advance(Resolution::server_failure, io);
            return done() ? Input::completed : Input::advanced;
        }
        Response response;
        const auto match = Response::parse(packet, question_, response);
        if (match == Match::unrelated)
            return Input::ignored;
        if (match == Match::malformed)
            return Input::malformed;
        if (match == Match::truncated) {
            if (transport_ == Transport::udp)
                retry_same(Transport::tcp, io);
            else
                advance(Resolution::server_failure, io);
            return done() ? Input::completed : Input::advanced;
        }
        if (match == Match::unsupported ||
            (match == Match::okay && (response.rcode == 1 || response.rcode == 16))) {
            if (edns()) {
                servers_[server_].no_edns = true;
                retry_same(transport_, io);
            } else
                advance(Resolution::server_failure, io);
            return done() ? Input::completed : Input::advanced;
        }
        if (response.rcode && response.rcode != 3) {
            advance(Resolution::server_failure, io);
            return done() ? Input::completed : Input::advanced;
        }
        // Semantic selection runs while the packet/transport remain retained.
        // A valid envelope can still contain an unusable alias graph/referral.
        const auto decision = io.classify(response);
        if (decision == Acceptance::next_server) {
            advance(Resolution::server_failure, io);
            return done() ? Input::completed : Input::advanced;
        }
        if (decision == Acceptance::capacity) {
            finish(Resolution::capacity, io);
            return Input::completed;
        }
        finish(Resolution::answer, io, &response);
        return Input::completed;
    }

    template <class Io> bool cancel(Io& io, bool shutdown = false) {
        if (phase_ == Phase::unused || phase_ == Phase::done)
            return false;
        finish(shutdown ? Resolution::stopped : Resolution::cancelled, io);
        return true;
    }
};
}

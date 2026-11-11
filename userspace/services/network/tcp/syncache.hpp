/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2001 McAfee, Inc.
 * Copyright (c) 2006,2013 Andre Oppermann, Internet Business Solutions AG
 * All rights reserved.
 *
 * This software was developed for the FreeBSD Project by Jonathan Lemon
 * and McAfee Research, the Security Research Division of McAfee, Inc. under
 * DARPA/SPAWAR contract N66001-01-C-8035 ("CBOSS"), as part of the
 * DARPA CHATS research program. [2001 McAfee, Inc.]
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
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

// Native SYN-cache window-policy snapshot; reference paths are in TCP-PORT.md.
#pragma once
#include "wire.hpp"
#include "recovery.hpp"
#include "receive_policy.hpp"
#include "receive_pool.hpp"
#include "tuple.hpp"

namespace network::tcp {
struct NoSynTicket {
    bool active() const {
        return true;
    }
};

/** Owner-local, prepaid half-open state. Inspired by FreeBSD's syncache boundary:
 * no full socket/receive/send allocation until the final ACK is checked. Full
 * cache or listener budget drops SYNs; there is no unbounded fallback list.
 * The caller supplies unpredictable ISS values and authenticated listener IDs.
 * Output copies synchronously and never calls back into the cache. */
template <unsigned Capacity = 64, class Ticket = NoSynTicket, class Family = IPv4Family> class SynCache {
    using Tuple = BasicTuple<Family>;
public:
    struct Entry {
        Tuple tuple;
        Ticket ticket;
        uint64_t listener{}, expires{}, retry{}, sent_at{};
        uint32_t iss{}, irs{}, timestamp{};
        uint16_t mss{}, window{};
        ReceivePolicy receive; // Frozen local SYN credit and growth ceiling.
        ReceivePool::Reservation funding; // Optional owner-private SYN credit.
        uint8_t scale{}, attempts{};
        bool used{}, timestamps{}, scaling{}, sack{}, sent{}, retransmitted{};

        Segment syn_segment() const {
            Segment s;
            s.header = {tuple.peer_port, tuple.local_port, irs, 0, window, 0, syn};
            s.options.has_mss = true;
            s.options.mss = mss;
            s.options.has_timestamp = timestamps;
            s.options.timestamp = timestamp;
            s.options.has_scale = scaling;
            s.options.scale = scale;
            s.options.sack_permitted = sack;
            return s;
        }
    };

private:
    Entry entries_[Capacity]{};
    unsigned occupied_{}; // Owner-only; avoids scanning an unused protocol family.

    template <class Output> bool emit(Entry& e, uint64_t now, Output& output) {
        Header h{e.tuple.local_port, e.tuple.peer_port, e.iss, e.irs + 1, uint16_t(e.receive.initial), 0, syn | ack};
        Options o;
        o.has_mss = true;
        o.mss = 1500 - Family::ip_header - 20;
        o.has_scale = e.scaling;
        o.scale = e.receive.scale();
        o.has_timestamp = e.timestamps;
        o.timestamp = uint32_t(now / 1000000);
        o.echo = e.timestamp;
        o.sack_permitted = e.sack;
        if (!output.emit(e.tuple.local, e.tuple.peer, h, o, {})) return false;
        if (!e.sent) { e.sent = true; e.sent_at = now; }
        else e.retransmitted = true;
        return true;
    }

public:
    unsigned size(uint64_t listener = 0) const {
        if (!listener) return occupied_;
        unsigned count = 0;
        for (const auto& e : entries_)
            count += e.used && (!listener || e.listener == listener);
        return count;
    }

    Entry* find(const Tuple& tuple) {
        for (auto& e : entries_)
            if (e.used && e.tuple == tuple)
                return &e;
        return nullptr;
    }

    /** Pure validation; caller expands then removes only after all preparation
     * and tuple publication succeeds. Failed allocation leaves the cache intact. */
    Entry* acknowledged(const Tuple& tuple, const Segment& s) {
        auto* e = find(tuple);
        if (!e || !(s.header.flags & ack) || (s.header.flags & (syn | rst)) ||
            s.header.acknowledgement != e->iss + 1 || s.header.sequence != e->irs + 1 ||
            (e->timestamps && s.options.has_timestamp && before(s.options.timestamp, e->timestamp)))
            return nullptr;
        return e;
    }

    template <class Output>
    bool insert(uint64_t listener, unsigned limit, const Tuple& tuple, const Segment& s,
                uint32_t iss, uint64_t now, Output& output, Ticket ticket = {},
                ReceivePolicy receive = {}, ReceivePool* pool = nullptr) {
        if (!receive.valid() || !listener || !tuple.local_port || !tuple.peer_port || !(s.header.flags & syn) ||
            (s.header.flags & (ack | rst | fin)))
            return false;
        if (auto* existing = find(tuple)) {
            if (existing->listener != listener || existing->irs != s.header.sequence)
                return false;
            // Duplicate SYN does not extend expiry or change negotiated state.
            // The ordinary timer rate bounds repeated SYNACK output under flood.
            if (now >= existing->retry && emit(*existing, now, output))
                existing->retry = deadline(now, second);
            return true;
        }
        if (size(listener) >= limit)
            return false;
        for (auto& e : entries_)
            if (!e.used) {
                ReceivePool::Reservation funding;
                if (pool) {
                    const auto chunks = (receive.initial + ReceiveChunk::bytes - 1) /
                                            ReceiveChunk::bytes + 1;
                    funding = ReceivePool::Reservation(*pool, chunks);
                    if (!funding) return false; // Do not advertise unbacked SYN credit.
                }
                e = {};
                e.funding = static_cast<ReceivePool::Reservation&&>(funding);
                e.ticket = static_cast<Ticket&&>(ticket);
                e.tuple = tuple;
                e.listener = listener;
                e.iss = iss;
                e.irs = s.header.sequence;
                e.window = s.header.window;
                e.receive = receive;
                e.mss = s.options.has_mss && s.options.mss ? s.options.mss : Family::default_mss;
                e.scaling = s.options.has_scale;
                e.scale = e.scaling ? s.options.scale : 0;
                e.timestamps = s.options.has_timestamp;
                e.timestamp = e.timestamps ? s.options.timestamp : 0;
                e.sack = s.options.sack_permitted;
                e.used = true;
                ++occupied_;
                e.expires = deadline(now, 75 * second);
                e.retry = deadline(now, second);
                // A full output lane retains a single prepaid cache entry.
                (void)emit(e, now, output);
                return true;
            }
        return false;
    }

    void erase(Entry& e) {
        if (e.used) --occupied_;
        e = {};
    }

    /// Quiescent owner shutdown, including entries for remote listeners.
    void clear() {
        for (auto& e : entries_)
            if (e.used) erase(e);
    }

    void release(uint64_t listener) {
        for (auto& e : entries_)
            if (e.used && e.listener == listener)
                erase(e);
    }

    /** Pending handshakes retain their concrete local address until expiry. */
    template <class Local> bool configuration_allowed(Local local) const {
        for (const auto& entry : entries_)
            if (entry.used && !local(entry.tuple.local))
                return false;
        return true;
    }

    template <class Local> void withdraw(Local local) {
        for (auto& entry : entries_)
            if (entry.used && !local(entry.tuple.local))
                erase(entry);
    }

    uint64_t next_deadline() const {
        if (!occupied_) return UINT64_MAX;
        uint64_t result = UINT64_MAX;
        for (const auto& e : entries_)
            if (e.used) {
                if (e.expires < result)
                    result = e.expires;
                if (e.retry < result)
                    result = e.retry;
            }
        return result;
    }

    template <class Output> void tick(uint64_t now, Output& output) {
        if (!occupied_) return;
        for (auto& e : entries_) {
            if (!e.used)
                continue;
            if (!e.ticket.active() || now >= e.expires) {
                erase(e);
                continue;
            }
            if (now >= e.retry && emit(e, now, output)) {
                if (e.attempts < 6)
                    ++e.attempts;
                e.retry = deadline(now, (uint64_t(1) << e.attempts) * second);
            }
        }
    }
};
}

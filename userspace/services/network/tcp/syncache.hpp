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
#include <new>
#include <stdlib.h>

namespace network::tcp {
struct NoSynTicket {
    bool active() const {
        return true;
    }
    static uint64_t retirement_epoch() { return 0; }
};

/** Owner-local, demand-allocated half-open state. Inspired by FreeBSD's syncache boundary:
 * no full socket/receive/send allocation until the final ACK is checked. The
 * listener and receive-memory budgets govern admission for each new SYN.
 * The caller supplies unpredictable ISS values and authenticated listener IDs.
 * Output copies synchronously and never calls back into the cache. */
template <class Ticket = NoSynTicket, class Family = IPv4Family> class SynCache {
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
        bool timestamps{}, scaling{}, sack{}, sent{}, retransmitted{};
        Entry* hash_next{};
        size_t timer_index{};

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
    // Entries stay stable through rehash and timer reordering. Allocate both
    // index arrays together so no timer publication can fail after admission.
    Entry** indexes_{};
    size_t capacity_{}, occupied_{};
    const uint64_t seed_;
    uint64_t retirement_epoch_ = Ticket::retirement_epoch();
    static constexpr size_t first_capacity = 16;

    Entry** timers() const { return indexes_ + capacity_; }

    size_t bucket(const Tuple& tuple, size_t capacity) const {
        auto hash = Family::hash(tuple.local, tuple.peer) ^ seed_;
        hash ^= (uint64_t(tuple.local_port) << 16 | tuple.peer_port) * 0x9e3779b97f4a7c15ull;
        hash = (hash ^ (hash >> 30)) * 0xbf58476d1ce4e5b9ull;
        return (hash ^ (hash >> 27)) & (capacity - 1);
    }

    bool grow() {
        if (capacity_ > SIZE_MAX / (4 * sizeof(Entry*)))
            return false;
        const size_t next = capacity_ ? capacity_ * 2 : first_capacity;
        auto** storage = static_cast<Entry**>(calloc(next * 2, sizeof(Entry*)));
        if (!storage)
            return false;
        for (size_t i = 0; i < occupied_; ++i) {
            auto* entry = timers()[i];
            storage[next + i] = entry;
            auto*& head = storage[bucket(entry->tuple, next)];
            entry->hash_next = head;
            head = entry;
        }
        free(indexes_);
        indexes_ = storage;
        capacity_ = next;
        return true;
    }

    static uint64_t due(const Entry& e) {
        return e.retry < e.expires ? e.retry : e.expires;
    }

    void exchange(size_t a, size_t b) {
        auto** heap = timers();
        auto* entry = heap[a];
        heap[a] = heap[b];
        heap[b] = entry;
        heap[a]->timer_index = a;
        heap[b]->timer_index = b;
    }

    void reorder(size_t i) {
        auto** heap = timers();
        while (i && due(*heap[i]) < due(*heap[(i - 1) / 2])) {
            const auto parent = (i - 1) / 2;
            exchange(i, parent);
            i = parent;
        }
        while (i < occupied_ / 2) {
            size_t child = i * 2 + 1;
            if (child + 1 < occupied_ && due(*heap[child + 1]) < due(*heap[child]))
                ++child;
            if (due(*heap[i]) <= due(*heap[child]))
                break;
            exchange(i, child);
            i = child;
        }
    }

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
    explicit SynCache(uint64_t seed = 0) : seed_(seed) {}
    SynCache(const SynCache&) = delete;
    SynCache& operator=(const SynCache&) = delete;
    ~SynCache() { clear(); }

    size_t size() const { return occupied_; }

    Entry* find(const Tuple& tuple) {
        if (!occupied_)
            return nullptr;
        for (auto* entry = indexes_[bucket(tuple, capacity_)]; entry; entry = entry->hash_next)
            if (entry->tuple == tuple) {
                if (entry->ticket.active())
                    return entry;
                erase(*entry);
                break;
            }
        return nullptr;
    }

    /** Validate the live entry; caller removes it only after all preparation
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
    bool insert(uint64_t listener, const Tuple& tuple, const Segment& s,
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
            if (now >= existing->retry && emit(*existing, now, output)) {
                existing->retry = deadline(now, second);
                reorder(existing->timer_index);
            }
            return true;
        }
        if (!ticket.active())
            return false;
        ReceivePool::Reservation funding;
        if (pool) {
            const auto chunks = (receive.initial + ReceiveChunk::bytes - 1) / ReceiveChunk::bytes + 1;
            funding = ReceivePool::Reservation(*pool, chunks);
            if (!funding)
                return false; // Do not advertise unbacked SYN credit.
        }
        if (occupied_ == capacity_ && !grow())
            return false;
        auto* bytes = malloc(sizeof(Entry));
        if (!bytes)
            return false;
        auto& e = *new (bytes) Entry{};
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
        e.expires = deadline(now, 75 * second);
        e.retry = deadline(now, second);
        auto*& head = indexes_[bucket(tuple, capacity_)];
        e.hash_next = head;
        head = &e;
        timers()[occupied_] = &e;
        e.timer_index = occupied_++;
        reorder(e.timer_index);
        (void)emit(e, now, output);
        return true;
    }

    void erase(Entry& e) {
        auto** link = &indexes_[bucket(e.tuple, capacity_)];
        while (*link != &e)
            link = &(*link)->hash_next;
        *link = e.hash_next;
        const auto removed = e.timer_index;
        --occupied_;
        if (removed < occupied_) {
            timers()[removed] = timers()[occupied_];
            timers()[removed]->timer_index = removed;
            reorder(removed);
        }
        e.~Entry();
        free(&e);
        if (!occupied_ && capacity_ > first_capacity) {
            free(indexes_);
            indexes_ = nullptr;
            capacity_ = 0;
        }
    }

    void clear() {
        // Quiescent owner shutdown. The timer array visits every live entry
        // exactly once without updating an index that is about to be freed.
        while (occupied_) {
            auto* entry = timers()[--occupied_];
            entry->~Entry();
            free(entry);
        }
        free(indexes_);
        indexes_ = nullptr;
        capacity_ = 0;
    }

    // Rare topology edits may match any entry. Scan once before modifying the
    // heap, so an erase cannot move an unvisited entry behind the iterator.
    template <class Match> void remove_matching(Match match) {
        for (size_t bucket_index = 0; bucket_index < capacity_; ++bucket_index) {
            auto* e = indexes_[bucket_index];
            while (e) {
                auto* next = e->hash_next;
                if (match(*e))
                    erase(*e);
                e = next;
            }
        }
    }

    void release(uint64_t listener) {
        remove_matching([&](const Entry& entry) { return entry.listener == listener; });
    }

    /** Pending handshakes retain their concrete local address until expiry. */
    template <class Local> bool configuration_allowed(Local local) const {
        for (size_t i = 0; i < occupied_; ++i)
            if (!local(timers()[i]->tuple.local))
                return false;
        return true;
    }

    template <class Local> void withdraw(Local local) {
        remove_matching([&](const Entry& entry) { return !local(entry.tuple.local); });
    }

    uint64_t next_deadline() const {
        if (!occupied_)
            return UINT64_MAX;
        return retirement_epoch_ == Ticket::retirement_epoch() ? due(*timers()[0]) : 0;
    }

    template <class Output> void tick(uint64_t now, Output& output) {
        const auto epoch = Ticket::retirement_epoch();
        if (epoch != retirement_epoch_) {
            // A listener can close on a remote owner. Only scan when it changes
            // the retirement epoch, keeping ordinary timer work proportional to
            // the number of due entries.
            retirement_epoch_ = epoch;
            remove_matching([](const Entry& e) { return !e.ticket.active(); });
        }
        // A fairness quantum, independent of admitted cache size.
        for (unsigned work = 0; work < 64 && occupied_ && due(*timers()[0]) <= now; ++work) {
            auto& e = *timers()[0];
            if (!e.ticket.active() || now >= e.expires) {
                erase(e);
                continue;
            }
            if (!emit(e, now, output)) {
                e.retry = deadline(now, second / 1000);
            } else {
                if (e.attempts < 6)
                    ++e.attempts;
                e.retry = deadline(now, (uint64_t(1) << e.attempts) * second);
            }
            reorder(0);
        }
    }

};
}

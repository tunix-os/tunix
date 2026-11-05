#pragma once
#include "wire.hpp"
#include "recovery.hpp"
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
template <unsigned Capacity = 64, class Ticket = NoSynTicket> class SynCache {
public:
    struct Entry {
        Tuple tuple;
        Ticket ticket;
        uint64_t listener{}, expires{}, retry{};
        uint32_t iss{}, irs{}, timestamp{};
        uint16_t mss{}, window{};
        uint8_t scale{}, attempts{};
        bool used{}, timestamps{}, scaling{}, sack{};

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

    template <class Output> bool emit(Entry& e, uint64_t now, Output& output) {
        Header h{e.tuple.local_port, e.tuple.peer_port, e.iss, e.irs + 1, 32768, 0, syn | ack};
        Options o;
        o.has_mss = true;
        o.mss = 1460;
        o.has_scale = e.scaling;
        o.has_timestamp = e.timestamps;
        o.timestamp = uint32_t(now / 1000000);
        o.echo = e.timestamp;
        o.sack_permitted = e.sack;
        return output.emit(e.tuple.local, e.tuple.peer, h, o, {});
    }

public:
    unsigned size(uint64_t listener = 0) const {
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
                uint32_t iss, uint64_t now, Output& output, Ticket ticket = {}) {
        if (!listener || !tuple.local_port || !tuple.peer_port || !(s.header.flags & syn) ||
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
                e = {};
                e.ticket = static_cast<Ticket&&>(ticket);
                e.tuple = tuple;
                e.listener = listener;
                e.iss = iss;
                e.irs = s.header.sequence;
                e.window = s.header.window;
                e.mss = s.options.has_mss && s.options.mss ? s.options.mss : 536;
                e.scaling = s.options.has_scale;
                e.scale = e.scaling ? s.options.scale : 0;
                e.timestamps = s.options.has_timestamp;
                e.timestamp = e.timestamps ? s.options.timestamp : 0;
                e.sack = s.options.sack_permitted;
                e.used = true;
                e.expires = deadline(now, 75 * second);
                e.retry = deadline(now, second);
                // A full output lane retains a single prepaid cache entry.
                (void)emit(e, now, output);
                return true;
            }
        return false;
    }

    void erase(Entry& e) {
        e = {};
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

    uint64_t next_deadline() const {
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

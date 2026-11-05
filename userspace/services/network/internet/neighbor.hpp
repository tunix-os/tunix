#pragma once
#include "wire.hpp"

namespace network::internet {
/** ARP state belongs to one exact interface owner. No eviction of unresolved
 * entries: flood admission fails without disturbing existing clients. Learning
 * only accepts solicited replies or requests addressed to this interface. */
template <size_t Slots = 16> class Neighbors {
public:
    enum class State { empty, incomplete, reachable, failed };

    struct Entry {
        State state{};
        uint32_t address{};
        Mac mac{};
        uint64_t next{}, expires{};
        unsigned attempts{};
    };

private:
    Entry entries_[Slots]{};

public:
    static constexpr uint64_t retry = 1000000000, reachable = 60000000000ull;

    Entry* find(uint32_t address) {
        for (auto& e : entries_)
            if (e.state != State::empty && e.address == address)
                return &e;
        return nullptr;
    }

    Entry* resolve(uint32_t address, uint64_t now) {
        if (auto* e = find(address))
            return e;
        for (auto& e : entries_)
            if (e.state == State::empty) {
                e = {};
                e.state = State::incomplete;
                e.address = address;
                e.next = now;
                return &e;
            }
        return nullptr;
    }

    bool learn(uint32_t address, Mac mac, uint64_t now, bool request_to_us) {
        auto* e = find(address);
        if (!request_to_us && (!e || e->state != State::incomplete))
            return false;
        if (!e)
            e = resolve(address, now);
        if (!e)
            return false;
        e->state = State::reachable;
        e->mac = mac;
        e->expires = now + reachable;
        return true;
    }

    template <class Request, class Failed> void tick(uint64_t now, Request request, Failed failed) {
        for (auto& e : entries_) {
            if (e.state == State::reachable && now >= e.expires)
                e = {};
            if (e.state == State::failed && now >= e.expires)
                e = {};
            if (e.state != State::incomplete || now < e.next)
                continue;
            if (e.attempts == 3) {
                failed(e.address);
                e.state = State::failed;
                e.expires = now + retry;
            } else {
                // Backpressure must not create an unbounded busy retry loop.
                request(e.address);
                ++e.attempts;
                e.next = now + retry;
            }
        }
    }

    uint64_t next_deadline() const {
        uint64_t result = UINT64_MAX;
        for (const auto& e : entries_) {
            const auto at = e.state == State::incomplete ? e.next : e.expires;
            if (e.state != State::empty && at < result) result = at;
        }
        return result;
    }

    template <class Visit> void visit(Visit visitor) const {
        for (const auto& entry : entries_)
            if (entry.state != State::empty) visitor(entry);
    }

    void clear() {
        for (auto& e : entries_)
            e = {};
    }
};
}

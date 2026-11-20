#pragma once
#include "discovery.hpp"

namespace network::ipv6 {
/** Owner-confined RFC 4861 neighbor cache. STALE entries are usable immediately;
 * traffic triggers DELAY then unicast PROBE instead of stalling transmission.
 * Active entries never evict unresolved work. All callbacks are bounded/nonblocking. */
template <unsigned Slots = 64> class Neighbors {
public:
    enum class State { empty, incomplete, reachable, stale, delay, probe, failed };

    struct Entry {
        Address address;
        internet::Mac mac;
        State state{};
        bool router{};
        unsigned attempts{};
        uint64_t deadline{};

        bool usable() const {
            return state == State::reachable || state == State::stale || state == State::delay ||
                   state == State::probe;
        }
    };

    static constexpr uint64_t second = 1000000000;

private:
    Entry entries_[Slots]{};
    uint64_t reachable_ = 30 * second, retry_ = second;

public:
    void timers(uint64_t reachable, uint64_t retry) {
        if (reachable)
            reachable_ = reachable;
        if (retry)
            retry_ = retry;
    }

    Entry* find(Address address) {
        for (auto& entry : entries_)
            if (entry.state != State::empty && entry.address == address)
                return &entry;
        return nullptr;
    }

    Entry* resolve(Address address, uint64_t now, bool* timers_changed = nullptr) {
        if (!address.unicast())
            return nullptr;
        if (auto* entry = find(address)) {
            if (entry->state == State::reachable && now >= entry->deadline)
                entry->state = State::stale;
            if (entry->state == State::stale) {
                entry->state = State::delay;
                entry->deadline = now + 5 * second;
                if (timers_changed) *timers_changed = true;
            }
            return entry;
        }
        Entry* slot = nullptr;
        for (auto& entry : entries_)
            if (entry.state == State::empty ||
                (entry.state == State::failed && now >= entry.deadline)) {
                slot = &entry;
                break;
            }
        if (!slot)
            return nullptr;
        *slot = {};
        slot->address = address;
        slot->state = State::incomplete;
        slot->deadline = now;
        if (timers_changed) *timers_changed = true;
        return slot;
    }

    /** NS/RA source learning creates STALE state, never reachability proof. */
    void learn(Address address, internet::Mac mac, bool router, uint64_t now) {
        if (!mac.unicast())
            return;
        auto* entry = resolve(address, now);
        if (!entry)
            return;
        if (!entry->usable() || !(entry->mac == mac)) {
            entry->mac = mac;
            entry->state = State::stale;
            entry->deadline = UINT64_MAX;
        }
        entry->router = router;
    }

    /** Advertisement processing must not create unsolicited new cache entries.
     * A non-override changed MAC invalidates reachability without replacing it. */
    bool advertise(const Discovery& message, uint64_t now) {
        auto* entry = find(message.target);
        if (!entry || message.type != 136)
            return false;
        if (entry->state == State::incomplete) {
            if (!message.has_mac)
                return false;
            entry->mac = message.mac;
            entry->state = message.solicited ? State::reachable : State::stale;
        } else {
            const bool changed = message.has_mac && !(entry->mac == message.mac);
            if (changed && !message.override_link) {
                if (entry->state == State::reachable) {
                    entry->state = State::stale;
                    entry->deadline = UINT64_MAX;
                }
                return false;
            }
            if (message.has_mac)
                entry->mac = message.mac;
            if (message.solicited)
                entry->state = State::reachable;
            else if (changed)
                entry->state = State::stale;
        }
        entry->router = message.router;
        entry->attempts = 0;
        entry->deadline = entry->state == State::reachable ? now + reachable_ : UINT64_MAX;
        return true;
    }

    void confirm(Address address, uint64_t now) {
        if (auto* entry = find(address); entry && entry->usable()) {
            entry->state = State::reachable;
            entry->attempts = 0;
            entry->deadline = now + reachable_;
        }
    }

    template <class Probe, class Failed> void tick(uint64_t now, Probe probe, Failed failed) {
        for (auto& entry : entries_) {
            if (now < entry.deadline)
                continue;
            if (entry.state == State::reachable) {
                entry.state = State::stale;
                entry.deadline = UINT64_MAX;
            } else if (entry.state == State::delay) {
                entry.state = State::probe;
                entry.attempts = 0;
            }
            if (entry.state != State::incomplete && entry.state != State::probe)
                continue;
            if (entry.attempts == 3) {
                entry.state = State::failed;
                entry.deadline = now + retry_;
                failed(entry.address);
            } else {
                probe(entry.address, entry.state == State::probe, entry.mac);
                ++entry.attempts;
                entry.deadline = now + retry_;
            }
        }
    }

    uint64_t deadline() const {
        uint64_t out = UINT64_MAX;
        for (const auto& entry : entries_)
            if (entry.state != State::empty && entry.state != State::failed && entry.deadline < out)
                out = entry.deadline;
        return out;
    }

    void clear() {
        for (auto& entry : entries_)
            entry = {};
    }
};
}

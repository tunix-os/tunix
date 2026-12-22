// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "discovery.hpp"
#include "egress.hpp"
#include "../neighbor_index.hpp"

namespace network::ipv6 {
/** Owner-confined RFC 4861 neighbor cache. STALE entries are usable immediately;
 * traffic triggers DELAY then unicast PROBE instead of stalling transmission.
 * Active entries never evict unresolved work. All callbacks are bounded/nonblocking. */
class Neighbors {
public:
    enum class State { empty, incomplete, reachable, stale, delay, probe, failed };

    struct Entry : EgressPeer {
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
    struct Hash {
        uint64_t operator()(Address address, uint64_t seed) const {
            uint64_t lo, hi;
            memcpy(&lo, address.bytes, sizeof(lo));
            memcpy(&hi, address.bytes + sizeof(lo), sizeof(hi));
            return neighbor_hash_mix(lo ^ neighbor_hash_mix(hi ^ seed));
        }
    };

    using Index = NeighborIndex<Address, Entry, Hash>;
    using Node = Index::Node;
    Index index_;

    // Linux NDISC collection defaults, applied independently to each link owner.
    const size_t soft_limit_, hard_limit_;
    uint64_t last_collection_{}, next_forced_collection_{};
    uint64_t reachable_ = 30 * second, retry_ = second;
    static constexpr uint64_t collection_interval = 5 * second, stale_age = 60 * second;

    static uint64_t after(uint64_t now, uint64_t delay) {
        return delay <= UINT64_MAX - now ? now + delay : UINT64_MAX;
    }

    void collect(uint64_t now) {
        last_collection_ = now;
        next_forced_collection_ = UINT64_MAX;
        // Reclaim toward the soft threshold, keeping the remaining warm entries.
        const auto target = index_.size() > soft_limit_ ? soft_limit_ : index_.size() - 1;
        for (auto& head : index_.buckets()) {
            auto** link = &head;
            while (auto* node = *link) {
                // Leave unresolved work and active reachability probes alone.
                const auto eligible = node->head ? UINT64_MAX
                                      : node->state == State::stale
                                          ? after(node->last_used, collection_interval)
                                      : node->state == State::failed ? node->deadline
                                                                     : UINT64_MAX;
                if (eligible != UINT64_MAX && now >= eligible) {
                    index_.discard(link);
                    if (index_.size() == target) {
                        next_forced_collection_ = now;
                        return;
                    }
                } else {
                    if (eligible < next_forced_collection_)
                        next_forced_collection_ = eligible;
                    link = &node->next;
                }
            }
        }
    }

    void mark_stale(Node& node, uint64_t now) {
        node.state = State::stale;
        const auto eligible = after(node.last_used, collection_interval);
        if (eligible < next_forced_collection_)
            next_forced_collection_ = eligible;
        index_.arm(node, after(now, stale_age));
    }

    Node* allocate(Address address, uint64_t now) {
        if (index_.size() &&
            ((index_.size() >= hard_limit_ && now >= next_forced_collection_) ||
             (index_.size() >= soft_limit_ && now >= after(last_collection_, collection_interval))))
            collect(now);
        if (index_.size() >= hard_limit_)
            return nullptr;
        auto* node = index_.insert(address, now);
        if (node)
            node->last_used = now;
        return node;
    }

public:
    explicit Neighbors(size_t soft_limit = 512, size_t hard_limit = 1024)
        : soft_limit_(soft_limit), hard_limit_(hard_limit) {}

    void seed(uint64_t value) {
        index_.seed(value);
    }

    void timers(uint64_t reachable, uint64_t retry) {
        if (reachable)
            reachable_ = reachable;
        if (retry)
            retry_ = retry;
    }

    Entry* find(Address address) {
        return index_.lookup(address);
    }

    const Entry* find(Address address) const {
        return index_.lookup(address);
    }

    /// Borrowed result, valid until a subsequent mutation can reclaim it.
    Entry* resolve(Address address, uint64_t now, bool* timers_changed = nullptr) {
        if (!address.unicast())
            return nullptr;
        if (auto* node = index_.lookup(address)) {
            node->last_used = now;
            if (node->state == State::stale ||
                (node->state == State::reachable && now >= node->deadline)) {
                node->state = State::delay;
                index_.arm(*node, after(now, 5 * second));
                if (timers_changed)
                    *timers_changed = true;
            }
            return node;
        }
        auto* node = allocate(address, now);
        if (!node)
            return nullptr;
        node->state = State::incomplete;
        index_.arm(*node, now);
        if (timers_changed)
            *timers_changed = true;
        return node;
    }

    /** NS/RA source learning creates STALE state, never reachability proof. */
    void learn(Address address, internet::Mac mac, bool router, uint64_t now) {
        if (!mac.unicast())
            return;
        auto* entry = index_.lookup(address);
        if (!entry && address.unicast())
            entry = allocate(address, now);
        if (!entry)
            return;
        entry->last_used = now;
        if (!entry->usable() || entry->state == State::stale || !(entry->mac == mac)) {
            entry->mac = mac;
            mark_stale(*entry, now);
        }
        entry->router = router;
    }

    /** Advertisement processing must not create unsolicited new cache entries.
     * A non-override changed MAC invalidates reachability without replacing it. */
    bool advertise(const Discovery& message, uint64_t now) {
        auto* entry = index_.lookup(message.target);
        if (!entry || message.type != 136)
            return false;
        if (entry->state == State::incomplete || entry->state == State::failed) {
            if (!message.has_mac)
                return false;
            entry->mac = message.mac;
            entry->state = message.solicited ? State::reachable : State::stale;
        } else {
            const bool changed = message.has_mac && !(entry->mac == message.mac);
            if (changed && !message.override_link) {
                if (entry->state == State::reachable) {
                    mark_stale(*entry, now);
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
        entry->last_used = now;
        if (entry->state == State::reachable) {
            entry->attempts = 0;
            index_.arm(*entry, after(now, reachable_));
        } else if (entry->state == State::stale) {
            entry->attempts = 0;
            mark_stale(*entry, now);
        }
        return true;
    }

    void confirm(Address address, uint64_t now) {
        if (auto* entry = index_.lookup(address); entry && entry->usable()) {
            entry->state = State::reachable;
            entry->attempts = 0;
            entry->last_used = now;
            index_.arm(*entry, after(now, reachable_));
        }
    }

    template <class Probe, class Failed> void tick(uint64_t now, Probe probe, Failed failed) {
        // Limit protocol work per owner turn. Remaining due timers keep their
        // deadline and cause an immediate retry after the other owner work.
        constexpr unsigned timer_batch = 64;
        for (unsigned i = 0; i < timer_batch; ++i) {
            const auto at = deadline();
            if (at == UINT64_MAX || at > now)
                break;
            auto& entry = index_.first();
            if (entry.state == State::reachable) {
                mark_stale(entry, now);
                continue;
            }
            if (entry.state == State::stale || entry.state == State::failed) {
                if (entry.head)
                    index_.arm(entry, after(now, collection_interval));
                else
                    index_.discard(entry);
                continue;
            }
            if (entry.state == State::delay) {
                entry.state = State::probe;
                entry.attempts = 0;
            }
            if (entry.attempts == 3) {
                entry.state = State::failed;
                index_.arm(entry, after(now, retry_));
                failed(entry.address);
            } else {
                probe(entry.address, entry.state == State::probe, entry.mac);
                ++entry.attempts;
                index_.arm(entry, after(now, retry_));
            }
        }
        if (!index_.size())
            clear();
    }

    uint64_t deadline() const {
        return index_.deadline();
    }

    void clear() {
        index_.clear();
        last_collection_ = next_forced_collection_ = 0;
    }
};
}

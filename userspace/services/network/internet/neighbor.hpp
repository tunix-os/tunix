// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "wire.hpp"
#include "../neighbor_index.hpp"

namespace network::internet {
struct NeighborSettings {
    static constexpr size_t default_soft = 512, default_hard = 1024, default_bytes = 212992;
    size_t soft = default_soft, hard = default_hard, queue_bytes = default_bytes;
};

inline constexpr NeighborSettings default_neighbors{};

/** ARP state belongs to one attachment owner. Queued packets keep their
 * neighbor record alive. Collect only idle records and keep probing bounded. */
template <class Pending> class Neighbors {
public:
    enum class State { incomplete = 1, reachable, failed };

    struct Entry {
        State state{State::incomplete};
        uint32_t address{};
        Mac mac{};
        uint64_t deadline{};
        unsigned attempts{};
        Pending *head{}, *tail{};
        size_t queued_bytes{};
        Entry *ready_previous{}, *ready_next{};
        bool ready{};
    };

private:
    struct Hash {
        uint64_t operator()(uint32_t address, uint64_t seed) const {
            return neighbor_hash_mix(seed ^ address);
        }
    };

    using Index = NeighborIndex<uint32_t, Entry, Hash>;
    Index index_;
    const NeighborSettings& settings_;
    uint64_t last_collection_{}, next_collection_{};

    static constexpr uint64_t retry = 1000000000, reachable = 60000000000ull,
                              collection_interval = 5 * retry;

    static uint64_t after(uint64_t now, uint64_t delay) {
        return delay <= UINT64_MAX - now ? now + delay : UINT64_MAX;
    }

    void collect(uint64_t now) {
        last_collection_ = now;
        next_collection_ = UINT64_MAX;
        const auto target = index_.size() > settings_.soft ? settings_.soft : index_.size() - 1;
        for (auto& bucket : index_.buckets()) {
            auto** link = &bucket;
            while (auto* node = *link) {
                const auto eligible = node->head || node->state == State::incomplete ? UINT64_MAX
                                      : node->state == State::failed
                                          ? node->deadline
                                          : after(node->last_used, collection_interval);
                if (eligible != UINT64_MAX && now >= eligible) {
                    index_.discard(link);
                    if (index_.size() == target) {
                        next_collection_ = now;
                        return;
                    }
                } else {
                    if (eligible < next_collection_)
                        next_collection_ = eligible;
                    link = &node->next;
                }
            }
        }
    }

public:
    explicit Neighbors(const NeighborSettings& settings) : settings_(settings) {}

    void seed(uint64_t value) {
        index_.seed(value);
    }

    const Entry* find(uint32_t address) const {
        return index_.lookup(address);
    }

    Entry* touch(uint32_t address, uint64_t now) {
        auto* node = index_.lookup(address);
        if (node)
            node->last_used = now;
        return node;
    }

    // Cold admission. The owner looked up the address before building a packet.
    Entry* insert(uint32_t address, uint64_t now) {
        if (index_.size() && ((index_.size() >= settings_.hard && now >= next_collection_) ||
                              (index_.size() >= settings_.soft &&
                               now >= after(last_collection_, collection_interval))))
            collect(now);
        if (index_.size() >= settings_.hard)
            return nullptr;
        auto* node = index_.insert(address, now);
        if (node)
            node->last_used = now;
        return node;
    }

    Entry* learn(uint32_t address, Mac mac, uint64_t now, bool request_to_us) {
        auto* entry = index_.lookup(address);
        if (!request_to_us && (!entry || entry->state != State::incomplete))
            return nullptr;
        if (!entry)
            entry = static_cast<typename Index::Node*>(insert(address, now));
        if (!entry)
            return nullptr;
        entry->state = State::reachable;
        entry->mac = mac;
        entry->last_used = now;
        const auto eligible = after(now, collection_interval);
        if (eligible < next_collection_)
            next_collection_ = eligible;
        index_.arm(*entry, after(now, reachable));
        return entry;
    }

    // Queued bytes have just drained. Make the entry eligible for collection
    // again even if it was skipped during an earlier scan.
    void drained(Entry& entry) {
        if (entry.state == State::incomplete)
            return;
        const auto& node = static_cast<const typename Index::Node&>(entry);
        const auto eligible = entry.state == State::failed
                                  ? node.deadline
                                  : after(node.last_used, collection_interval);
        if (eligible < next_collection_)
            next_collection_ = eligible;
    }

    template <class Request, class Failed, class Restart>
    void tick(uint64_t now, Request request, Failed failed, Restart restart) {
        constexpr unsigned batch = 64;
        for (unsigned i = 0; i < batch; ++i) {
            const auto deadline = next_deadline();
            if (deadline == UINT64_MAX || now < deadline)
                break;
            auto& entry = index_.first();
            if (entry.state == State::reachable && entry.head) {
                entry.state = State::incomplete;
                entry.attempts = 0;
                restart(entry);
            } else if (entry.state != State::incomplete) {
                if (entry.head)
                    index_.arm(entry, after(now, retry));
                else
                    index_.discard(entry);
                continue;
            }
            if (entry.attempts == 3) {
                entry.state = State::failed;
                index_.arm(entry, after(now, retry));
                failed(entry);
            } else {
                if (request(entry.address))
                    ++entry.attempts;
                index_.arm(entry, after(now, retry));
            }
        }
        if (!index_.size())
            index_.clear();
    }

    uint64_t next_deadline() const {
        return index_.deadline();
    }

    template <class Visit> void visit(Visit visitor) const {
        index_.visit(visitor);
    }

    // A flush is allowed to retain existing packet ownership and restart its ARP.
    template <class Restart> void flush(uint64_t now, Restart restart) {
        for (auto& bucket : index_.buckets()) {
            auto** link = &bucket;
            while (auto* node = *link) {
                if (node->head) {
                    node->state = State::incomplete;
                    node->attempts = 0;
                    index_.arm(*node, now);
                    restart(*node);
                    link = &node->next;
                } else {
                    index_.discard(link);
                }
            }
        }
    }

    // The link owner retires all packet references before calling clear.
    void clear() {
        index_.clear();
        next_collection_ = last_collection_ = 0;
    }
};
}

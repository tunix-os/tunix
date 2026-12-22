// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "neighbor_index.hpp"
#include <string.h>

namespace network {
/** Path MTU exceptions live on one admitted link. The destination and selected
 * next hop identify a path under that owner. Insert only after validating the
 * quoted packet against transmitted traffic. */
template <class Address, size_t Buckets, unsigned ExtraDepth = 0> class PathMtuCache {
    struct Key {
        Address destination, next;
        bool operator==(const Key&) const = default;
    };

    struct Path {
        Key address{};
        uint64_t deadline{};
        uint16_t mtu{};
    };

    struct Hash {
        static uint64_t address(Address value, uint64_t seed) {
            if constexpr (sizeof(Address) == sizeof(uint32_t)) {
                return neighbor_hash_mix(seed ^ value);
            } else {
                uint64_t low, high;
                memcpy(&low, value.bytes, sizeof(low));
                memcpy(&high, value.bytes + sizeof(low), sizeof(high));
                return neighbor_hash_mix(low ^ neighbor_hash_mix(high ^ seed));
            }
        }

        uint64_t operator()(const Key& key, uint64_t seed) const {
            return address(key.destination, address(key.next, seed));
        }
    };

    NeighborIndex<Key, Path, Hash, Buckets> index_;
    uint64_t entropy_{};

public:
    static constexpr uint64_t lifetime = 600000000000ull;

    void seed(uint64_t value) {
        index_.seed(value);
        entropy_ = value;
    }

    uint16_t limit(Address destination, Address next, uint16_t link, uint64_t now) const {
        const auto* path = index_.lookup({destination, next});
        return path && now < path->deadline && path->mtu < link ? path->mtu : link;
    }

    bool reduce(Address destination, Address next, uint16_t mtu, uint16_t link, uint64_t now) {
        const Key key{destination, next};
        auto* path = index_.lookup(key);
        const auto current = path && now < path->deadline && path->mtu < link ? path->mtu : link;
        if (mtu >= current)
            return false;
        const auto expires = now <= UINT64_MAX - lifetime ? now + lifetime : UINT64_MAX;
        if (path) {
            path->mtu = mtu;
            index_.arm(*path, expires);
            return true;
        }

        path = index_.insert(key, expires);
        if (!path)
            return false;
        path->mtu = mtu;

        // Linux uses five plus a random value below five as its per-bucket
        // reclaim point. IPv4 applies it before inserting the new exception.
        constexpr unsigned reclaim = 5;
        const unsigned target = reclaim + neighbor_hash_mix(++entropy_) % reclaim + ExtraDepth;
        for (;;) {
            auto* oldest = path->next;
            unsigned depth = 1;
            for (auto* item = path->next; item; item = item->next) {
                ++depth;
                if (item->deadline <= oldest->deadline)
                    oldest = item;
            }
            if (depth <= target)
                break;
            index_.discard(*oldest);
        }
        return true;
    }

    uint64_t deadline() const {
        return index_.deadline();
    }

    void tick(uint64_t now) {
        if (!index_.size() || now < index_.deadline())
            return;
        constexpr unsigned batch = 32;
        for (unsigned i = 0; i < batch && index_.size() && now >= index_.deadline(); ++i)
            index_.discard(index_.first());
        if (!index_.size())
            clear();
    }

    void clear() {
        index_.clear();
    }
};
}

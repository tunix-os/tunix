// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "byte_budget.hpp"
#include "neighbor_index.hpp"
#include <string.h>

namespace network {
/** Exact packet evidence for an ICMP quote. Keys include the chosen next hop,
 * and the caller validates local address and wire framing before lookup. */
template <class Address> struct QuoteKey {
    Address source, destination, next;
    uint64_t first;
    uint16_t id{}, length{}; ///< IPv4 fields. IPv6 has no base-header identification.
    uint8_t protocol{};

    bool operator==(const QuoteKey&) const = default;

    static uint64_t prefix(const uint8_t* bytes) {
        uint64_t value;
        memcpy(&value, bytes, sizeof(value));
        return value;
    }

    uint64_t hash(uint64_t seed) const {
        if constexpr (sizeof(Address) == sizeof(uint32_t)) {
            seed = neighbor_hash_mix(seed ^ (uint64_t(source) << 32 | destination));
            seed = neighbor_hash_mix(seed ^ (uint64_t(next) << 32 | uint64_t(id) << 16 | length));
        } else {
            const Address* addresses[]{&source, &destination, &next};
            for (const auto* address : addresses) {
                uint64_t low, high;
                memcpy(&low, address->bytes, sizeof(low));
                memcpy(&high, address->bytes + sizeof(low), sizeof(high));
                seed = neighbor_hash_mix(seed ^ low ^ neighbor_hash_mix(high));
            }
        }
        return neighbor_hash_mix(first ^ seed ^ protocol);
    }
};

/** Owner-local hash and expiry FIFO. The index and stable numeric slots grow
 * together. Normal record, lookup, consumption and expiry need no allocation.
 * Pressure can discard the oldest evidence from this owner only. */
template <class Key, uint64_t Lifetime> class QuoteHistory {
    static constexpr size_t absent = SIZE_MAX;

    struct Entry {
        Key key;
        uint64_t hash, deadline;
        size_t next_hash, older, newer;
    };

    ByteBudget& budget_;
    Entry* entries_{};
    size_t* buckets_{};
    size_t capacity_{}, slots_{}, free_{absent}, head_{absent}, tail_{absent};
    uint64_t seed_{};

    static constexpr size_t stride = sizeof(Entry) + sizeof(size_t);

    size_t bucket(uint64_t hash) const {
        return hash & (capacity_ - 1);
    }

    bool grow() {
        if (capacity_ > SIZE_MAX / stride / 2)
            return false;
        const auto next = capacity_ ? capacity_ * 2 : 16;
        const auto added = (next - capacity_) * stride;
        if (!budget_.charge(added))
            return false;
        auto* storage = realloc(entries_, next * stride);
        if (!storage) {
            budget_.release(added);
            return false;
        }
        entries_ = static_cast<Entry*>(storage);
        capacity_ = next;
        buckets_ = reinterpret_cast<size_t*>(entries_ + capacity_);
        memset(buckets_, 0xff, capacity_ * sizeof(*buckets_));
        for (auto index = head_; index != absent; index = entries_[index].newer) {
            auto& entry = entries_[index];
            auto& link = buckets_[bucket(entry.hash)];
            entry.next_hash = link;
            link = index;
        }
        return true;
    }

    size_t find(const Key& key, uint64_t hash) const {
        if (capacity_)
            for (auto index = buckets_[bucket(hash)]; index != absent;
                 index = entries_[index].next_hash)
                if (entries_[index].hash == hash && entries_[index].key == key)
                    return index;
        return absent;
    }

    void unlink_age(const Entry& entry) {
        (entry.older == absent ? head_ : entries_[entry.older].newer) = entry.newer;
        (entry.newer == absent ? tail_ : entries_[entry.newer].older) = entry.older;
    }

    void append_age(size_t index, uint64_t deadline) {
        auto& entry = entries_[index];
        entry.deadline = deadline;
        // Normal owner timestamps append. Preserve exact expiry order if a
        // queued timestamp predates records already published on this owner.
        auto older = tail_;
        while (older != absent && entries_[older].deadline > deadline)
            older = entries_[older].older;
        const auto newer = older == absent ? head_ : entries_[older].newer;
        (older == absent ? head_ : entries_[older].newer) = index;
        (newer == absent ? tail_ : entries_[newer].older) = index;
        entry.older = older;
        entry.newer = newer;
    }

    void erase(size_t index) {
        auto& entry = entries_[index];
        auto* link = &buckets_[bucket(entry.hash)];
        while (*link != index)
            link = &entries_[*link].next_hash;
        *link = entry.next_hash;
        unlink_age(entry);
        entry.next_hash = free_;
        free_ = index;
    }

public:
    explicit QuoteHistory(ByteBudget& budget) : budget_(budget) {}

    QuoteHistory(const QuoteHistory&) = delete;
    QuoteHistory& operator=(const QuoteHistory&) = delete;

    ~QuoteHistory() {
        clear();
    }

    void seed(uint64_t value) {
        if (head_ == absent)
            seed_ = value;
    }

    void remember(const Key& key, uint64_t now) {
        const auto deadline = now <= UINT64_MAX - Lifetime ? now + Lifetime : UINT64_MAX;
        const auto hash = key.hash(seed_);
        if (const auto prior = find(key, hash); prior != absent) {
            unlink_age(entries_[prior]);
            append_age(prior, deadline);
            return;
        }

        if (free_ == absent && slots_ == capacity_ && !grow()) {
            if (head_ == absent)
                return;
            erase(head_);
        }
        size_t index;
        if (free_ != absent) {
            index = free_;
            free_ = entries_[index].next_hash;
        } else {
            index = slots_++;
        }
        auto& link = buckets_[bucket(hash)];
        new (&entries_[index]) Entry{key, hash, 0, link, absent, absent};
        link = index;
        append_age(index, deadline);
    }

    bool contains(const Key& key, uint64_t now) const {
        const auto index = find(key, key.hash(seed_));
        return index != absent && now < entries_[index].deadline;
    }

    void consume(const Key& key) {
        const auto index = find(key, key.hash(seed_));
        if (index != absent)
            erase(index);
        if (head_ == absent && capacity_)
            clear();
    }

    uint64_t deadline() const {
        return head_ == absent ? UINT64_MAX : entries_[head_].deadline;
    }

    void tick(uint64_t now) {
        constexpr unsigned batch = 64;
        for (unsigned i = 0; i < batch && head_ != absent && now >= deadline(); ++i)
            erase(head_);
        if (head_ == absent && capacity_)
            clear();
    }

    void clear() {
        if (!capacity_)
            return;
        free(entries_);
        budget_.release(capacity_ * stride);
        entries_ = nullptr;
        buckets_ = nullptr;
        capacity_ = slots_ = 0;
        free_ = head_ = tail_ = absent;
    }
};
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "configuration/buffer.hpp"

namespace network {
inline uint64_t neighbor_hash_mix(uint64_t value) {
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
    return value ^ (value >> 31);
}

/** Stable owner-confined records with a growable address index and an indexed
 * deadline heap. Protocol owners decide admission, state and collection. */
template <class Key, class Record, class Hash, size_t FixedBuckets = 0> class NeighborIndex {
    static_assert(!(FixedBuckets & (FixedBuckets - 1)));

public:
    struct Node : Record {
        Node* next{};
        size_t timer{};
        uint64_t last_used{};
    };

private:
    configuration::Buffer<Node*> buckets_, timers_;
    uint64_t hash_seed_{};

    size_t bucket(const Key& address, size_t capacity) const {
        return size_t(Hash{}(address, hash_seed_)) & (capacity - 1);
    }

    Node* chain(const Key& address) const {
        return buckets_.count ? buckets_[bucket(address, buckets_.count)] : nullptr;
    }

public:
    Node* lookup(const Key& address) const {
        for (auto* node = chain(address); node; node = node->next)
            if (node->address == address)
                return node;
        return nullptr;
    }

private:
    bool grow_index() {
        if (FixedBuckets ? buckets_.count != 0 : timers_.count < buckets_.count)
            return true;
        configuration::Buffer<Node*> grown;
        if (buckets_.count > SIZE_MAX / 2)
            return false;
        const auto size = FixedBuckets ? FixedBuckets : buckets_.count ? 2 * buckets_.count : 16;
        if (!grown.reserve(size))
            return false;
        while (grown.count < size)
            grown.append(nullptr);
        for (auto* head : buckets_)
            while (head) {
                auto* node = head;
                head = head->next;
                auto& chain = grown[bucket(node->address, size)];
                node->next = chain;
                chain = node;
            }
        buckets_ = static_cast<decltype(buckets_)&&>(grown);
        return true;
    }

    void exchange(size_t a, size_t b) {
        auto* left = timers_[a];
        auto* right = timers_[b];
        timers_[a] = right;
        timers_[b] = left;
        right->timer = a;
        left->timer = b;
    }

    void order_timer(size_t at) {
        while (at && timers_[at]->deadline < timers_[(at - 1) / 2]->deadline) {
            const auto parent = (at - 1) / 2;
            exchange(at, parent);
            at = parent;
        }
        while (at < timers_.count / 2) {
            auto child = at * 2 + 1;
            if (child + 1 < timers_.count &&
                timers_[child + 1]->deadline < timers_[child]->deadline)
                ++child;
            if (timers_[at]->deadline <= timers_[child]->deadline)
                break;
            exchange(at, child);
            at = child;
        }
    }

public:
    void arm(Node& node, uint64_t at) {
        node.deadline = at;
        order_timer(node.timer);
    }

    void discard(Node** link) {
        auto* node = *link;
        *link = node->next;
        const auto last = --timers_.count;
        if (node->timer != last) {
            auto* moved = timers_[last];
            timers_[node->timer] = moved;
            moved->timer = node->timer;
            order_timer(moved->timer);
        }
        free(node);
    }

    void discard(Node& node) {
        auto** link = &buckets_[bucket(node.address, buckets_.count)];
        while (*link != &node)
            link = &(*link)->next;
        discard(link);
    }

    Node* insert(const Key& address, uint64_t at) {
        if (!grow_index() || !timers_.reserve(timers_.count + 1))
            return nullptr;
        auto* storage = malloc(sizeof(Node));
        if (!storage)
            return nullptr;
        auto* node = new (storage) Node{};
        node->address = address;
        node->deadline = at;
        auto& chain = buckets_[bucket(address, buckets_.count)];
        node->next = chain;
        chain = node;
        node->timer = timers_.count;
        timers_.append(node); // Prepaid before publishing the record.
        order_timer(node->timer);
        return node;
    }

    ~NeighborIndex() {
        clear();
    }

    void seed(uint64_t value) {
        if (!size())
            hash_seed_ = value;
    }

    size_t size() const {
        return timers_.count;
    }

    Node& first() {
        return *timers_[0];
    }

    // Collector traverses bucket links; erase may advance the current link.
    auto& buckets() {
        return buckets_;
    }

    uint64_t deadline() const {
        return size() ? timers_[0]->deadline : UINT64_MAX;
    }

    template <class Visit> void visit(Visit visit) const {
        for (auto* node : timers_)
            visit(static_cast<const Record&>(*node));
    }

    void clear() {
        for (auto* node : timers_)
            free(node);
        timers_.clear();
        buckets_.clear();
    }
};
}

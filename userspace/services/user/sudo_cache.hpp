// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/account_exec.h>
#include <tunix/internal/object_index.hpp>
#include <stdlib.h>
#include <new>

namespace service::users {
/** Authentication timestamps for local sudo only. The writer gate covers lookup,
 * refresh and invalidation. Session numbers are kernel attachment incarnations,
 * independent of changing foreground jobs. Every use still needs a live review. */
class SudoCache {
public:
    SudoCache() = default;
    SudoCache(const SudoCache&) = delete;
    SudoCache& operator=(const SudoCache&) = delete;

    ~SudoCache() {
        clear();
    }

    uint64_t deadline() const {
        return first_ ? first_->until : UINT64_MAX;
    }

    void expire(uint64_t now) {
        while (first_ && first_->until <= now)
            erase(first_);
    }

    void clear() {
        while (first_)
            erase(first_);
    }

    /// Return the exact monotonic expiry or zero for a cache miss.
    uint64_t current(const tunix_account_review& peer, uint64_t revision, uint64_t now) {
        expire(now);
        auto* item = find(peer);
        return now && item && item->login == peer.login && item->revision == revision ? item->until
                                                                                      : 0;
    }

    /// A failed allocation loses the convenience of caching, never the policy check.
    void remember(const tunix_account_review& peer, uint64_t revision, uint64_t now, uint64_t ttl) {
        if (!peer.uid || !peer.login || !peer.session || !now || !ttl || ttl > UINT64_MAX - now)
            return;
        expire(now);
        auto* item = find(peer);
        if (item) {
            unlink(item);
        } else {
            auto* storage = malloc(sizeof(Entry));
            if (!storage)
                return;
            item = new (storage) Entry{};
            index_.insert(item->node, key(peer), item);
        }
        item->login = peer.login;
        item->revision = revision;
        item->until = now + ttl;
        // One immutable timeout per provider. Monotonic refresh order is expiry order.
        item->previous = tail_;
        item->next = nullptr;
        *tail_ = item;
        tail_ = &item->next;
    }

    void forget(const tunix_account_review& peer, bool all) {
        if (!all) {
            if (auto* item = find(peer))
                erase(item);
            return;
        }
        const auto first = Key(peer.uid) << 64;
        while (auto* node = index_.lower_bound(first)) {
            if ((node->key >> 64) != peer.uid)
                break;
            erase(static_cast<Entry*>(node->object));
        }
    }

private:
    using Key = unsigned __int128;

    struct Entry {
        tunix::internal::ObjectNode node;
        uint64_t login, revision, until;
        Entry** previous;
        Entry* next;
    };

    tunix::internal::ObjectIndex index_;
    Entry* first_ = nullptr;
    Entry** tail_ = &first_;

    static Key key(const tunix_account_review& peer) {
        return (Key(peer.uid) << 64) | peer.session;
    }

    Entry* find(const tunix_account_review& peer) {
        auto* node = index_.find(key(peer));
        return node ? static_cast<Entry*>(node->object) : nullptr;
    }

    void unlink(Entry* item) {
        *item->previous = item->next;
        if (item->next)
            item->next->previous = item->previous;
        else
            tail_ = item->previous;
    }

    void erase(Entry* item) {
        unlink(item);
        index_.remove(item->node);
        free(item);
    }
};
}

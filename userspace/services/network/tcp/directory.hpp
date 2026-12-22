// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "listener.hpp"
#include <tunix/internal/object_index.hpp>
#include <new>
#include <stdlib.h>
#include <pthread.h>
#include <errno.h>

namespace network::tcp {
/** Value-only routing publication. A lookup is advisory; the receiving owner
 * rechecks tuple and nonrecycled ID after consuming its private input lane. */
template <class Family = IPv4Family> struct BasicBinding {
    using Tuple = BasicTuple<Family>;
    uint64_t endpoint{};
    Tuple tuple;
    unsigned owner{};
    bool listener{}, reuse{};
};

using Binding = BasicBinding<>;
using Binding6 = BasicBinding<IPv6Family>;

/** Bind ownership and listener routing share a local-port lock. Established
 * tuples have their own shards so a data lookup never takes the port lock.
 * Writers take port then tuple. Each admitted socket supplies both index nodes,
 * allocated before taking either lock and destroyed after unlinking them. */
template <unsigned Shards = 16, class Family = IPv4Family> class Directory {
    using Tuple = BasicTuple<Family>;
    using Binding = BasicBinding<Family>;
    using Listener = BasicListener<Family>;
    using Index = tunix::internal::ObjectIndex;
    using Node = tunix::internal::ObjectNode;
    using Key = unsigned __int128;
    static_assert(Shards);

    struct Record {
        Binding value;
        typename Listener::Ref pin;
        Node bound, routed;
    };

    struct PortShard {
        pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        Index bound, listeners;
    } ports_[Shards];

    struct FlowShard {
        pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        Index tuples;
    } connections_[Shards];

    uint32_t ephemeral_;
    const uint64_t hash_seed_;

    struct Guard {
        pthread_mutex_t& lock;

        Guard(pthread_mutex_t& value) : lock(value) {
            pthread_mutex_lock(&lock);
        }

        ~Guard() {
            pthread_mutex_unlock(&lock);
        }
    };

    static Key key(uint64_t group, uint64_t endpoint = 0) {
        return (Key{group} << 64) | endpoint;
    }

    static Node* group_first(const Index& index, uint64_t group) {
        auto* node = index.lower_bound(key(group));
        return node && uint64_t(node->key >> 64) == group ? node : nullptr;
    }

    static Node* group_next(const Index& index, const Node& current, uint64_t group) {
        if (uint64_t(current.key) == UINT64_MAX)
            return nullptr;
        auto* node = index.lower_bound(current.key + 1);
        return node && uint64_t(node->key >> 64) == group ? node : nullptr;
    }

    static Record* record(const Node* node) {
        return node ? static_cast<Record*>(node->object) : nullptr;
    }

    static bool overlap(const Tuple& a, const Tuple& b) {
        return a.local_port == b.local_port && Family::overlap(a.local, b.local);
    }

    // Seeded distribution, not authentication or a cryptographic flood defense.
    // Include both addresses and ports so a busy listener's established flows
    // do not all contend on the local-port reservation lock.
    uint64_t flow_hash(const Tuple& tuple) const {
        uint64_t value = Family::hash(tuple.local, tuple.peer) ^ hash_seed_;
        value ^= (uint64_t(tuple.local_port) << 16 | tuple.peer_port) * 0x9e3779b97f4a7c15ull;
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
        return value ^ (value >> 31);
    }

    static Record* find_tuple(const Index& index, uint64_t hash, const Tuple& tuple) {
        for (auto* node = group_first(index, hash); node; node = group_next(index, *node, hash)) {
            auto* entry = record(node);
            if (entry->value.tuple == tuple)
                return entry;
        }
        return nullptr;
    }

    // Caller owns the port lock. Relink only new tuples; a repeated publish
    // of the same endpoint keeps the existing node and updates its value.
    int publish_connection(Record& entry, const Binding& value) {
        const auto hash = flow_hash(value.tuple);
        auto& shard = connections_[hash % Shards];
        Guard guard(shard.lock);
        if (auto* old = find_tuple(shard.tuples, hash, value.tuple)) {
            if (old != &entry)
                return EADDRINUSE;
        } else if (!shard.tuples.insert(entry.routed, key(hash, value.endpoint), &entry))
            return EADDRINUSE;
        entry.value = value;
        return 0;
    }

    void withdraw_connection(Record& entry) {
        const auto hash = flow_hash(entry.value.tuple);
        auto& shard = connections_[hash % Shards];
        Guard guard(shard.lock);
        shard.tuples.remove(entry.routed);
    }

    bool find_connection(const Tuple& tuple, Binding& result) {
        const auto hash = flow_hash(tuple);
        auto& shard = connections_[hash % Shards];
        Guard guard(shard.lock);
        if (auto* entry = find_tuple(shard.tuples, hash, tuple)) {
            result = entry->value;
            return true;
        }
        return false;
    }

    static Record* allocate() {
        auto* storage = malloc(sizeof(Record));
        return storage ? new (storage) Record{} : nullptr;
    }

    static void discard(Record* entry) {
        entry->~Record();
        free(entry);
    }

    int reserve(Record& entry, const Binding& value) {
        const auto port = value.tuple.local_port;
        auto& shard = ports_[port % Shards];
        Guard guard(shard.lock);
        for (auto* node = group_first(shard.bound, port); node;
             node = group_next(shard.bound, *node, port)) {
            const auto& old = record(node)->value;
            if (old.endpoint == value.endpoint)
                return EINVAL;
            if (overlap(old.tuple, value.tuple) && (!old.reuse || !value.reuse))
                return EADDRINUSE;
        }
        entry.value = value;
        shard.bound.insert(entry.bound, key(port, value.endpoint), &entry);
        return 0;
    }

public:
    explicit Directory(uint64_t seed) : ephemeral_(seed & 16383), hash_seed_(seed) {}

    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;

    ~Directory() {
        for (auto& shard : ports_) {
            while (auto* node = shard.bound.lower_bound(0)) {
                const auto value = record(node)->value;
                release(value);
            }
            pthread_mutex_destroy(&shard.lock);
        }
        for (auto& shard : connections_)
            pthread_mutex_destroy(&shard.lock);
    }

    int bind(Binding& value, bool privileged) {
        if (!value.endpoint || value.tuple.peer_port || value.listener)
            return EINVAL;
        if (value.tuple.local_port && value.tuple.local_port < 1024 && !privileged)
            return EACCES;
        auto* entry = allocate();
        if (!entry)
            return ENOMEM;
        if (value.tuple.local_port) {
            const auto result = reserve(*entry, value);
            if (result)
                discard(entry);
            return result;
        }
        int result = EADDRINUSE;
        for (unsigned attempt = 0; attempt < 16384; ++attempt) {
            auto candidate = value;
            candidate.tuple.local_port =
                49152 + (__atomic_fetch_add(&ephemeral_, 1u, __ATOMIC_RELAXED) & 16383);
            result = reserve(*entry, candidate);
            if (!result) {
                value = candidate;
                return 0;
            }
            if (result != EADDRINUSE)
                break;
        }
        discard(entry);
        return result;
    }

    /** Atomically turn an existing bind into a listener or active full tuple.
     * Wildcard binds become concrete on connect after route/source validation. */
    int update(const Binding& value, const typename Listener::Ref& listener = {}) {
        if (value.listener && value.tuple.peer_port)
            return EINVAL;
        typename Listener::Ref retired;
        const auto port = value.tuple.local_port;
        auto& shard = ports_[port % Shards];
        Guard guard(shard.lock);
        const auto identity = key(port, value.endpoint);
        auto* own = record(shard.bound.find(identity));
        if (!own)
            return EBADF;
        // A connected endpoint never retargets. The active listener may be
        // reconfigured in place, but cannot turn into an active connection.
        if (own->value.tuple.peer_port && !(own->value.tuple == value.tuple))
            return EINVAL;
        if (own->value.listener && !value.listener)
            return EINVAL;
        if (value.tuple.peer_port)
            return publish_connection(*own, value);
        if (value.listener) {
            for (auto* node = group_first(shard.listeners, port); node;
                 node = group_next(shard.listeners, *node, port)) {
                const auto* other = record(node);
                if (other != own && overlap(other->value.tuple, value.tuple))
                    return EADDRINUSE;
            }
            if (!own->value.listener)
                shard.listeners.insert(own->routed, identity, own);
        }
        if (listener) {
            retired = static_cast<typename Listener::Ref&&>(own->pin);
            own->pin = listener;
        }
        own->value = value;
        return 0;
    }

    /** Child admission is tied to an extant listener. A closing or TIME_WAIT
     * child retains its exact tuple and local-port reservation. */
    int child(uint64_t listener, const Binding& value) {
        if (!value.endpoint || !value.tuple.peer_port || value.listener)
            return EINVAL;
        auto* entry = allocate();
        if (!entry)
            return ENOMEM;
        const auto port = value.tuple.local_port;
        auto& shard = ports_[port % Shards];
        int error;
        {
            Guard guard(shard.lock);
            const auto identity = key(port, value.endpoint);
            auto* parent = record(shard.listeners.find(key(port, listener)));
            if (!parent || !overlap(parent->value.tuple, value.tuple))
                error = EBADF;
            else if (shard.bound.find(identity))
                error = EADDRINUSE;
            else if (!(error = publish_connection(*entry, value)))
                shard.bound.insert(entry->bound, identity, entry);
        }
        if (error)
            discard(entry);
        return error;
    }

    /** Return a lease only for the exact listener identity and local address. */
    typename Listener::Ref listener(uint64_t endpoint, const Tuple& tuple) {
        const auto port = tuple.local_port;
        auto& shard = ports_[port % Shards];
        Guard guard(shard.lock);
        const auto* entry = record(shard.listeners.find(key(port, endpoint)));
        return entry && overlap(entry->value.tuple, tuple) ? entry->pin : typename Listener::Ref{};
    }

    unsigned flow_owner(const Tuple& tuple, unsigned owners) const {
        return unsigned(flow_hash(tuple) % owners);
    }

    uint64_t hash_seed() const {
        return hash_seed_;
    }

    void close_listeners() {
        for (auto& shard : ports_) {
            Guard guard(shard.lock);
            for (auto* node = shard.listeners.lower_bound(0); node;
                 node = shard.listeners.lower_bound(node->key + 1))
                if (auto& pin = record(node)->pin; pin)
                    pin->close();
        }
    }

    /** Withdraw lookup immediately. A paused owner can defer the close latch
     * until an already offered accept has finished. */
    void release(const Binding& value, bool close_listener = true) {
        Record* retired;
        {
            const auto port = value.tuple.local_port;
            auto& shard = ports_[port % Shards];
            Guard guard(shard.lock);
            retired = record(shard.bound.find(key(port, value.endpoint)));
            if (!retired)
                return;
            if (retired->value.tuple.peer_port)
                withdraw_connection(*retired);
            else if (retired->value.listener)
                shard.listeners.remove(retired->routed);
            shard.bound.remove(retired->bound);
            if (close_listener && retired->pin)
                retired->pin->close();
        }
        discard(retired);
    }

    bool lookup(const Tuple& tuple, Binding& result) {
        if (find_connection(tuple, result))
            return true;
        const auto port = tuple.local_port;
        auto& shard = ports_[port % Shards];
        Guard guard(shard.lock);
        // Recheck under writer ordering so a concurrent child publication
        // cannot send a final ACK back through the listener fallback.
        if (find_connection(tuple, result))
            return true;
        const Binding* listener = nullptr;
        for (auto* node = group_first(shard.listeners, port); node;
             node = group_next(shard.listeners, *node, port)) {
            const auto& old = record(node)->value;
            if (overlap(old.tuple, tuple) && (!listener || old.tuple.local))
                listener = &old;
        }
        if (!listener)
            return false;
        result = *listener;
        return true;
    }
};
}

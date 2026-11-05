#pragma once
#include "syncache.hpp"
#include "listener.hpp"
#include <pthread.h>
#include <errno.h>

namespace network::tcp {
/** Value-only routing publication. A lookup is advisory; the receiving owner
 * rechecks tuple and nonrecycled ID after consuming its private input lane. */
struct Binding {
    uint64_t endpoint{};
    Tuple tuple;
    unsigned owner{};
    bool listener{}, reuse{};
};

/** Separate port-reservation and full-tuple lookup shards. Locks cover metadata only;
 * there is no allocation, packet copy, IPC or owner callback while locked.
 * Established traffic never takes a listener's port lock. Writers take the port
 * lock before a tuple lock; readers drop the tuple lock before listener lookup.
 * Accepted children retain independent tuple publications after listener close.
 * Both indexes are prepaid and bounded; full tuple shards refuse admission
 * without changing the existing bind. The receiving owner still rechecks IDs.
 */
template <unsigned Shards = 16, unsigned PerShard = 64> class Directory {
    static_assert(Shards && PerShard);

    struct Shard {
        pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        Binding entries[PerShard]{};
        Listener::Ref listeners[PerShard];
    } shards_[Shards], connections_[Shards];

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

    static bool overlap(const Tuple& a, const Tuple& b) {
        return a.local_port == b.local_port && (!a.local || !b.local || a.local == b.local);
    }

    // Seeded distribution, not authentication or a cryptographic flood defense.
    // Include both addresses and ports so a busy listener's established flows
    // do not all contend on the local-port reservation lock.
    uint64_t flow_hash(const Tuple& tuple) const {
        uint64_t value = (uint64_t(tuple.local) << 32 | tuple.peer) ^ hash_seed_;
        value ^= (uint64_t(tuple.local_port) << 16 | tuple.peer_port) * 0x9e3779b97f4a7c15ull;
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
        return value ^ (value >> 31);
    }

    unsigned connection_shard(const Tuple& tuple) const {
        return unsigned(flow_hash(tuple) % Shards);
    }

    // Caller owns the port reservation lock. Publish before dropping it; no
    // competing bind/release can observe a partially admitted connection.
    int publish_connection(const Binding& value) {
        auto& shard = connections_[connection_shard(value.tuple)];
        Guard guard(shard.lock);
        Binding* free = nullptr;
        for (auto& old : shard.entries) {
            if (!old.endpoint) {
                if (!free)
                    free = &old;
            } else if (old.tuple == value.tuple) {
                if (old.endpoint != value.endpoint)
                    return EADDRINUSE;
                old = value;
                return 0;
            }
        }
        if (!free)
            return ENOBUFS;
        *free = value;
        return 0;
    }

    void withdraw_connection(const Binding& value) {
        auto& shard = connections_[connection_shard(value.tuple)];
        Guard guard(shard.lock);
        for (auto& old : shard.entries)
            if (old.endpoint == value.endpoint && old.tuple == value.tuple) {
                old = {};
                return;
            }
    }

    bool find_connection(const Tuple& tuple, Binding& result) {
        auto& shard = connections_[connection_shard(tuple)];
        Guard guard(shard.lock);
        for (const auto& old : shard.entries)
            if (old.endpoint && old.tuple == tuple) {
                result = old;
                return true;
            }
        return false;
    }

    int reserve(const Binding& value) {
        auto& shard = shards_[value.tuple.local_port % Shards];
        Guard guard(shard.lock);
        Binding* free = nullptr;
        for (auto& old : shard.entries) {
            if (!old.endpoint) {
                if (!free)
                    free = &old;
                continue;
            }
            if (old.endpoint == value.endpoint)
                return EINVAL;
            if (overlap(old.tuple, value.tuple) && (!old.reuse || !value.reuse))
                return EADDRINUSE;
        }
        if (!free)
            return ENOBUFS;
        *free = value;
        return 0;
    }

public:
    explicit Directory(uint64_t seed) : ephemeral_(seed & 16383), hash_seed_(seed) {}

    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;

    ~Directory() {
        for (auto& shard : shards_)
            pthread_mutex_destroy(&shard.lock);
        for (auto& shard : connections_)
            pthread_mutex_destroy(&shard.lock);
    }

    int bind(Binding& value, bool privileged) {
        if (!value.endpoint || value.tuple.peer_port || value.listener)
            return EINVAL;
        if (value.tuple.local_port && value.tuple.local_port < 1024 && !privileged)
            return EACCES;
        if (value.tuple.local_port)
            return reserve(value);
        for (unsigned attempt = 0; attempt < 16384; ++attempt) {
            auto candidate = value;
            candidate.tuple.local_port =
                49152 + (__atomic_fetch_add(&ephemeral_, 1u, __ATOMIC_RELAXED) & 16383);
            const int result = reserve(candidate);
            if (!result) {
                value = candidate;
                return 0;
            }
            if (result != EADDRINUSE && result != ENOBUFS)
                return result;
        }
        return EADDRINUSE;
    }

    /** Atomically turn an existing bind into a listener or active full tuple.
     * Wildcard binds become concrete on connect after route/source validation. */
    int update(const Binding& value, const Listener::Ref& listener = {}) {
        if (value.listener && value.tuple.peer_port)
            return EINVAL;
        auto& shard = shards_[value.tuple.local_port % Shards];
        Guard guard(shard.lock);
        Binding* own = nullptr;
        for (auto& old : shard.entries) {
            if (!old.endpoint)
                continue;
            if (old.endpoint == value.endpoint) {
                own = &old;
                continue;
            }
            if (value.listener && old.listener && overlap(value.tuple, old.tuple))
                return EADDRINUSE;
            if (value.tuple.peer_port && old.tuple == value.tuple)
                return EADDRINUSE;
        }
        if (!own)
            return EBADF;
        // A connected endpoint never changes its four-tuple in place. A fresh
        // endpoint is required, so lookup identity cannot silently retarget.
        if (own->tuple.peer_port && !(own->tuple == value.tuple))
            return EINVAL;
        if (value.tuple.peer_port) {
            const int error = publish_connection(value);
            if (error)
                return error;
        }
        if (listener)
            shard.listeners[own - shard.entries] = listener;
        *own = value;
        return 0;
    }

    /** Child admission is tied to an extant listener, not SO_REUSEADDR. Exact
     * tuple uniqueness includes closing/TIME_WAIT children until retirement. */
    int child(uint64_t listener, const Binding& value) {
        if (!value.endpoint || !value.tuple.peer_port || value.listener)
            return EINVAL;
        auto& shard = shards_[value.tuple.local_port % Shards];
        Guard guard(shard.lock);
        Binding* free = nullptr;
        bool admitted = false;
        for (auto& old : shard.entries) {
            if (!old.endpoint) {
                if (!free)
                    free = &old;
                continue;
            }
            if (old.endpoint == listener && old.listener && overlap(old.tuple, value.tuple))
                admitted = true;
            if (old.tuple == value.tuple || old.endpoint == value.endpoint)
                return EADDRINUSE;
        }
        if (!admitted)
            return EBADF;
        if (!free)
            return ENOBUFS;
        const int error = publish_connection(value);
        if (error)
            return error;
        *free = value;
        return 0;
    }

    /** Pin a listener publication only after checking its nonrecycled identity.
     * The returned lease survives withdrawal, but closed admission stays closed.
     */
    Listener::Ref listener(uint64_t endpoint, const Tuple& tuple) {
        auto& shard = shards_[tuple.local_port % Shards];
        Guard guard(shard.lock);
        for (unsigned i = 0; i < PerShard; ++i)
            if (shard.entries[i].endpoint == endpoint && shard.entries[i].listener &&
                overlap(shard.entries[i].tuple, tuple))
                return shard.listeners[i];
        return {};
    }

    unsigned flow_owner(const Tuple& tuple, unsigned owners) const {
        return unsigned(flow_hash(tuple) % owners);
    }

    void close_listeners() {
        for (auto& shard : shards_) {
            Guard guard(shard.lock);
            for (auto& listener : shard.listeners)
                if (listener)
                    listener->close();
        }
    }

    void release(const Binding& value) {
        Listener::Ref retired;
        {
            auto& shard = shards_[value.tuple.local_port % Shards];
            Guard guard(shard.lock);
            for (unsigned i = 0; i < PerShard; ++i) {
                auto& old = shard.entries[i];
                if (old.endpoint != value.endpoint)
                    continue;
                if (old.tuple.peer_port)
                    withdraw_connection(old);
                retired = static_cast<Listener::Ref&&>(shard.listeners[i]);
                if (retired)
                    retired->close();
                old = {};
                break;
            }
        }
        // A final reference can free heap storage only after dropping the lock.
    }

    bool lookup(const Tuple& tuple, Binding& result) {
        if (find_connection(tuple, result))
            return true;
        auto& shard = shards_[tuple.local_port % Shards];
        Guard guard(shard.lock);
        // A child may have been published between the optimistic miss and this
        // lock. Recheck under writer ordering before falling back to a listener;
        // misrouting its final ACK could otherwise produce an erroneous reset.
        if (find_connection(tuple, result))
            return true;
        const Binding* listener = nullptr;
        for (const auto& old : shard.entries) {
            if (!old.endpoint || !overlap(old.tuple, tuple))
                continue;
            if (old.listener && (!listener || old.tuple.local))
                listener = &old;
        }
        if (!listener)
            return false;
        result = *listener;
        return true;
    }
};
}

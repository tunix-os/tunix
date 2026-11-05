#pragma once
#include "syncache.hpp"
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

/** Port-sharded bind/listener/four-tuple directory. Locks cover metadata only;
 * there is no allocation, packet copy, IPC or owner callback while locked.
 * Accepted children retain independent tuple publications after listener close. */
template <unsigned Shards = 16, unsigned PerShard = 64> class Directory {
    struct Shard {
        pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        Binding entries[PerShard]{};
    } shards_[Shards];

    uint32_t ephemeral_;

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
    explicit Directory(uint32_t seed) : ephemeral_(seed & 16383) {}

    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;

    ~Directory() {
        for (auto& shard : shards_)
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
    int update(const Binding& value) {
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
        *own = value;
        return 0;
    }

    /** Child admission is tied to an extant listener, not SO_REUSEADDR. Exact
     * tuple uniqueness includes closing/TIME_WAIT children until retirement. */
    int child(uint64_t listener, const Binding& value) {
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
            if (old.endpoint == listener && old.listener && old.owner == value.owner &&
                overlap(old.tuple, value.tuple))
                admitted = true;
            if (old.tuple == value.tuple || old.endpoint == value.endpoint)
                return EADDRINUSE;
        }
        if (!admitted)
            return EBADF;
        if (!free)
            return ENOBUFS;
        *free = value;
        return 0;
    }

    void release(const Binding& value) {
        auto& shard = shards_[value.tuple.local_port % Shards];
        Guard guard(shard.lock);
        for (auto& old : shard.entries)
            if (old.endpoint == value.endpoint) {
                old = {};
                return;
            }
    }

    bool lookup(const Tuple& tuple, Binding& result) {
        auto& shard = shards_[tuple.local_port % Shards];
        Guard guard(shard.lock);
        const Binding* listener = nullptr;
        for (const auto& old : shard.entries) {
            if (!old.endpoint || !overlap(old.tuple, tuple))
                continue;
            if (old.tuple.peer_port && old.tuple == tuple) {
                result = old;
                return true;
            }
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

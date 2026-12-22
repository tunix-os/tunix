// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../ip_address.hpp"
#include <pthread.h>
#include <stdint.h>
#include <errno.h>

namespace network::udp {
/** Value-only lookup result. owner/endpoint is a routing hint, not a pin: the
 * destination owner must recheck the nonrecycled endpoint before admission. */
template <class Family = IPv4Family> struct BasicBinding {
    uint64_t domain{}, endpoint{};
    uint32_t owner{};
    typename Family::Address address{}, peer_address{};
    uint16_t port{}, peer_port{};
    bool reuse{};
};

/** Port-sharded UDP bind registry shared by service workers. All overlapping
 * wildcard/concrete addresses land in the same shard. Locks cover metadata only;
 * no allocation, packet copy, IPC, owner wait or callback occurs under a lock.
 * Each endpoint has one owner which serializes its bind/connect/release commands.
 */
using Binding = BasicBinding<>;
using Binding6 = BasicBinding<IPv6Family>;

template <unsigned Shards = 16, unsigned PerShard = 64, class Family = IPv4Family> class Bindings {
    using Address = typename Family::Address;
    using Binding = BasicBinding<Family>;
    static_assert(Shards && PerShard);

    struct Shard {
        pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
        Binding entries[PerShard]{};
    } shards_[Shards];

    uint32_t ephemeral_{};

    struct Guard {
        pthread_mutex_t& mutex;

        explicit Guard(pthread_mutex_t& value) : mutex(value) {
            pthread_mutex_lock(&mutex);
        }

        ~Guard() {
            pthread_mutex_unlock(&mutex);
        }
    };

    int reserve(Binding value) {
        auto& shard = shards_[value.port % Shards];
        Guard guard(shard.mutex);
        Binding* free = nullptr;
        for (auto& entry : shard.entries) {
            if (!entry.endpoint) {
                if (!free)
                    free = &entry;
                continue;
            }
            if (entry.domain != value.domain || entry.port != value.port)
                continue;
            if (entry.endpoint == value.endpoint)
                return EINVAL;
            if (Family::overlap(entry.address, value.address) && (!entry.reuse || !value.reuse))
                return EADDRINUSE;
        }
        if (!free)
            return ENOBUFS;
        *free = value;
        return 0;
    }

public:
    /** Production startup supplies a CSPRNG seed; tests may use a fixed seed. */
    explicit Bindings(uint32_t seed) : ephemeral_(seed & 16383) {}

    Bindings(const Bindings&) = delete;
    Bindings& operator=(const Bindings&) = delete;

    ~Bindings() {
        for (auto& shard : shards_)
            pthread_mutex_destroy(&shard.mutex);
    }

    int bind(Binding& value, bool privileged) {
        if (!value.endpoint || !value.domain)
            return EINVAL;
        if (value.port && value.port < 1024 && !privileged)
            return EACCES;
        if (value.port)
            return reserve(value);
        for (unsigned attempt = 0; attempt < 16384; ++attempt) {
            const auto candidate = __atomic_fetch_add(&ephemeral_, 1u, __ATOMIC_RELAXED);
            auto prepared = value;
            prepared.port = uint16_t(49152 + (candidate & 16383));
            const auto result = reserve(prepared);
            if (!result) {
                value = prepared;
                return 0;
            }
            if (result != EADDRINUSE && result != ENOBUFS)
                return result;
        }
        return EADDRINUSE;
    }

    /** Peer association changes atomically with lookup. Source address policy
     * is validated by the owner before this call; port/domain/ID never change. */
    bool connect(const Binding& identity, Address address, uint16_t port) {
        auto& shard = shards_[identity.port % Shards];
        Guard guard(shard.mutex);
        for (auto& entry : shard.entries)
            if (entry.endpoint == identity.endpoint && entry.domain == identity.domain &&
                entry.port == identity.port) {
                entry.peer_address = address;
                entry.peer_port = port;
                return true;
            }
        return false;
    }

    void release(const Binding& identity) {
        auto& shard = shards_[identity.port % Shards];
        Guard guard(shard.mutex);
        for (auto& entry : shard.entries)
            if (entry.endpoint == identity.endpoint && entry.domain == identity.domain &&
                entry.port == identity.port) {
                entry = {};
                return;
            }
    }

    bool lookup(uint64_t domain, Address address, uint16_t port, Address source,
                uint16_t source_port, Binding& result) {
        auto& shard = shards_[port % Shards];
        Guard guard(shard.mutex);
        const Binding* best = nullptr;
        unsigned best_score = 0;
        for (const auto& entry : shard.entries) {
            if (!entry.endpoint || entry.domain != domain || entry.port != port ||
                (entry.address && entry.address != address) ||
                (entry.peer_port &&
                 (entry.peer_port != source_port || entry.peer_address != source)))
                continue;
            const unsigned score = (entry.peer_port ? 2 : 0) + (entry.address ? 1 : 0);
            // Connected peer, then concrete local address, then newest endpoint.
            // Shared unicast delivery goes to exactly one socket, never fanout.
            if (!best || score > best_score ||
                (score == best_score && entry.endpoint > best->endpoint)) {
                best = &entry;
                best_score = score;
            }
        }
        if (!best)
            return false;
        result = *best;
        return true;
    }
};
}

#pragma once
#include "owner.hpp"
#include <tunix/resolver.h>
#include <pthread.h>
#include <errno.h>

namespace network::resolver {
/** Cold publication only: a short mutex copies values, never calls owners/RPC.
 * Revisions are nonrecycled. Owners refresh at turn boundaries and active jobs
 * retain their immutable snapshots. No global packet-path quiescence is needed.
 */
class Policy {
    pthread_mutex_t mutex_ = PTHREAD_MUTEX_INITIALIZER;
    tunix_dns_config config_{};
    uint64_t revision_ = 1;

public:
    Policy() {
        auto& c = config_;
        c.generation = 1;
        c.timeout_ns = 5000000000ull;
        c.retry_ns = 500000000;
        c.retry_cap_ns = 2000000000;
        c.backpressure_ns = 10000000;
        c.rounds = 3;
        c.udp_payload = 1232;
        c.aliases = 8;
        c.addresses = 32;
        c.targets = 8;
        c.groups = 8;
        c.waiters = 32;
        c.jobs_per_turn = c.events_per_turn = 4;
        c.scan_steps = 64;
        c.completions = 16;
        c.stops = 4;
        c.cache_entries = 64;
        c.reclaim_steps = 16;
        c.positive_ttl = 86400;
        c.negative_ttl = 900;
        c.cache_bytes = 4 * 1024 * 1024;
    }

    Policy(const Policy&) = delete;
    Policy& operator=(const Policy&) = delete;

    uint64_t revision() const {
        return __atomic_load_n(&revision_, __ATOMIC_ACQUIRE);
    }

    void snapshot(tunix_dns_config& out) {
        pthread_mutex_lock(&mutex_);
        out = config_;
        pthread_mutex_unlock(&mutex_);
    }

    static bool valid(const tunix_dns_config& c) {
        RetryPolicy r{c.timeout_ns,      c.retry_ns, c.retry_cap_ns,
                      c.backpressure_ns, c.rounds,   c.udp_payload};
        SelectionPolicy s{c.aliases, c.addresses, c.targets};
        if (c.count > 8 || c.reserved || !r.valid() || !s.valid() || c.groups > 8 ||
            c.waiters > 32 || !c.jobs_per_turn || c.jobs_per_turn > 8 || !c.events_per_turn ||
            c.events_per_turn > 4 || !c.scan_steps || c.scan_steps > 256 || !c.completions ||
            c.completions > 256 || !c.stops || c.stops > 8 || c.cache_entries > 64 ||
            !c.reclaim_steps || c.reclaim_steps > 8192 || c.positive_ttl > 0x7fffffffu ||
            c.negative_ttl > 0x7fffffffu)
            return false;
        for (unsigned i = 0; i < 8; ++i) {
            const auto& v = c.servers[i];
            if (i >= c.count) {
                if (v.address || v.port || v.reserved || v.interface_id || v.attachment)
                    return false;
                continue;
            }
            Server server{v.address, v.port, v.interface_id, v.attachment};
            if (v.reserved || !server.valid())
                return false;
            for (unsigned j = 0; j < i; ++j) {
                const auto& w = c.servers[j];
                if (w.address == v.address && w.port == v.port &&
                    w.interface_id == v.interface_id && w.attachment == v.attachment)
                    return false;
            }
        }
        return true;
    }

    int replace(tunix_dns_config& c) {
        if (c.operation != 1 || !valid(c))
            return EINVAL;
        pthread_mutex_lock(&mutex_);
        int error = 0;
        if (c.generation != config_.generation)
            error = EAGAIN;
        else if (config_.generation == UINT64_MAX)
            error = EOVERFLOW;
        else {
            config_ = c;
            config_.operation = 0;
            ++config_.generation;
            __atomic_store_n(&revision_, config_.generation, __ATOMIC_RELEASE);
            c = config_;
        }
        pthread_mutex_unlock(&mutex_);
        return error;
    }
};
}

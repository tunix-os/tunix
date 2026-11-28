#pragma once
#include "owner.hpp"
#include "domains.hpp"
#include <tunix/resolver.h>
#include <pthread.h>
#include <errno.h>

namespace network::resolver {
/** Cold publication only: a short mutex copies values, never calls owners/RPC.
 * Revisions are nonrecycled. Owners refresh at turn boundaries and active jobs
 * retain their immutable snapshots. No global packet-path quiescence is needed.
 */
class Policy {
public:
    struct LearnedSuffix {
        uint64_t link{}, generation{};
        Name name;
        bool operator==(const LearnedSuffix&) const = default;
    };
    static constexpr unsigned learned_domain = 2; // Internal flag; static replacements reject it.
    struct Learned {
        tunix_dns_server server{};
        uint32_t source{};
    };

private:
    pthread_mutex_t mutex_ = PTHREAD_MUTEX_INITIALIZER;
    tunix_dns_config config_{};
    uint64_t revision_ = 1;
    Learned learned_[8]{};
    Server learned6_[8]{};
    LearnedSuffix suffixes6_[12]{};
    unsigned suffix_count6_{};
    bool ipv6_[8]{};
    network::ipv6::Address addresses6_[8]{};

    void changed() {
        const auto revision = __atomic_load_n(&revision_, __ATOMIC_RELAXED);
        if (revision == UINT64_MAX)
            __builtin_trap();
        __atomic_store_n(&revision_, revision + 1, __ATOMIC_RELEASE);
    }

public:
    Policy() {
        auto& c = config_;
        c.generation = 1;
        c.ndots = 1;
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

    /** Static general servers or an explicit root route own the general view.
     * Otherwise fill spare server slots with current, interface-bound leases.
     * Static domain masks retain their original indices and cannot select learned
     * servers. This is an internal snapshot, never accepted as a static edit. */
    void effective(tunix_dns_config& out, uint32_t (&sources)[8], Server* endpoints = nullptr) {
        pthread_mutex_lock(&mutex_);
        out = config_;
        out.generation = __atomic_load_n(&revision_, __ATOMIC_RELAXED);
        memset(sources, 0, sizeof(sources));
        if (endpoints)
            for (unsigned i = 0; i < out.count; ++i) {
                const auto& value = out.servers[i];
                endpoints[i] = {value.address, value.port, value.interface_id, value.attachment};
                endpoints[i].ipv6 = ipv6_[i];
                endpoints[i].address6 = addresses6_[i];
            }
        bool explicit_default = false;
        if (!select(config_, Name{}, &explicit_default) && !explicit_default)
            for (const auto& item : learned_)
                if (item.source && out.count < 8) {
                    sources[out.count] = item.source;
                    if (endpoints) endpoints[out.count] = {item.server.address, item.server.port,
                        item.server.interface_id, item.server.attachment, item.source};
                    out.servers[out.count++] = item.server;
                }
        if (!select(config_, Name{}, &explicit_default) && !explicit_default)
            for (const auto& item : learned6_)
                if (item.valid() && out.count < 8) {
                    if (endpoints) endpoints[out.count] = item;
                    out.servers[out.count++] = {0, item.port, 0, item.link, item.generation};
                }
        unsigned searches = 0;
        for (unsigned i = 0; i < out.domain_count; ++i) searches += bool(out.domains[i].flags & TUNIX_DNS_DOMAIN_SEARCH);
        for (unsigned n = 0; n < suffix_count6_; ++n) {
            const auto& suffix = suffixes6_[n];
            uint64_t mask = 0;
            for (unsigned i = config_.count; i < out.count; ++i)
                if (out.servers[i].interface_id == suffix.link && out.servers[i].attachment == suffix.generation)
                    mask |= uint64_t(1) << i;
            if (!mask) continue;
            tunix_dns_domain* slot = nullptr;
            bool exists = false;
            for (unsigned i = 0; i < out.domain_count; ++i) {
                auto& domain = out.domains[i];
                if (domain.name_bytes == suffix.name.size() && !memcmp(domain.name, suffix.name.data(), domain.name_bytes)) {
                    exists = true;
                    if (domain.flags & learned_domain) slot = &domain;
                    break;
                }
            }
            if (!exists && out.domain_count < 16) {
                slot = &out.domains[out.domain_count++];
                *slot = {};
                slot->flags = learned_domain;
                if (searches < 6) { slot->flags |= TUNIX_DNS_DOMAIN_SEARCH; ++searches; }
                slot->name_bytes = suffix.name.size();
                memcpy(slot->name, suffix.name.data(), slot->name_bytes);
            }
            if (slot) slot->servers |= mask;
        }
        pthread_mutex_unlock(&mutex_);
    }

    void replace_learned6(const Server (&learned)[8], const LearnedSuffix* suffixes = nullptr, unsigned count = 0) {
        if (count > 12 || (count && !suffixes)) __builtin_trap();
        pthread_mutex_lock(&mutex_);
        bool different = false;
        for (unsigned i = 0; i < 8; ++i) {
            different |= !(learned6_[i] == learned[i]);
            learned6_[i] = learned[i];
        }
        different |= suffix_count6_ != count;
        for (unsigned i = 0; i < count; ++i) {
            different |= !(suffixes6_[i] == suffixes[i]);
            suffixes6_[i] = suffixes[i];
        }
        suffix_count6_ = count;
        if (different) changed();
        pthread_mutex_unlock(&mutex_);
    }

    void replace_learned(const Learned (&learned)[8]) {
        pthread_mutex_lock(&mutex_);
        bool different = false;
        for (unsigned i = 0; i < 8; ++i) {
            const auto& a = learned_[i];
            const auto& b = learned[i];
            different |= a.source != b.source || a.server.address != b.server.address ||
                         a.server.port != b.server.port ||
                         a.server.interface_id != b.server.interface_id ||
                         a.server.attachment != b.server.attachment;
            learned_[i] = b;
        }
        if (different)
            changed();
        pthread_mutex_unlock(&mutex_);
    }

    static bool valid(const tunix_dns_config& c, const tunix_dns_config6* six = nullptr) {
        RetryPolicy r{c.timeout_ns,      c.retry_ns, c.retry_cap_ns,
                      c.backpressure_ns, c.rounds,   c.udp_payload};
        SelectionPolicy s{c.aliases, c.addresses, c.targets};
        // The legacy result protocol has 32 address positions per family.
        if (c.count > 8 || c.reserved || !r.valid() || !s.valid() ||
            !c.addresses || c.addresses > TUNIX_RESOLVE_ADDRESSES || c.groups > 8 ||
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
            if (six && six->families[i] == 10) {
                server.ipv6 = true;
                memcpy(server.address6.bytes, six->addresses6[i], 16);
            }
            if ((six && six->families[i] != 2 && six->families[i] != 10) || v.reserved || !server.valid())
                return false;
            for (unsigned j = 0; j < i; ++j) {
                const auto& w = c.servers[j];
                Server previous{w.address, w.port, w.interface_id, w.attachment};
                if (six && six->families[j] == 10) {
                    previous.ipv6 = true;
                    memcpy(previous.address6.bytes, six->addresses6[j], 16);
                }
                if (previous == server)
                    return false;
            }
        }
        DomainRoutes<16> routes;
        if (c.domain_count > 16 || c.ndots > 15)
            return false;
        unsigned searches = 0;
        for (unsigned i = 0; i < 16; ++i) {
            const auto& r = c.domains[i];
            if (i >= c.domain_count) {
                if (r.servers || r.name_bytes || r.flags)
                    return false;
                for (auto byte : r.name)
                    if (byte)
                        return false;
                continue;
            }
            if ((r.flags & ~TUNIX_DNS_DOMAIN_SEARCH) ||
                ((r.flags & TUNIX_DNS_DOMAIN_SEARCH) && ++searches > 6) || !r.name_bytes ||
                r.name_bytes > 255 || r.servers & ~((uint64_t(1) << c.count) - 1))
                return false;
            Name name;
            size_t at = 0;
            // Uncompressed names only; a pointer must not create a route alias.
            while (at < r.name_bytes) {
                const auto n = r.name[at++];
                if (n > 63 || n > r.name_bytes - at)
                    return false;
                if (!n)
                    break;
                at += n;
            }
            if (at != r.name_bytes || r.name[at - 1])
                return false;
            at = 0;
            if (!Name::decode(r.name, r.name_bytes, at, name) || at != r.name_bytes ||
                !routes.add(name, 1))
                return false;
        }
        return true;
    }

    /** Routing returns only the equally most-specific server set. Unreferenced
     * servers form the general pool. A root rule explicitly selects a default.
     * Availability is checked by the native transport, never by relaxing a match.
     */
    static uint64_t select(const tunix_dns_config& c, const Name& question,
                           bool* scoped = nullptr) {
        if (scoped)
            *scoped = false;
        if (!c.domain_count)
            return (uint64_t(1) << c.count) - 1;
        DomainRoutes<16> statics;
        for (unsigned i = 0; i < c.domain_count; ++i) {
            const auto& domain = c.domains[i];
            if (domain.flags & learned_domain) continue;
            Name name;
            size_t at = 0;
            if (!Name::decode(domain.name, domain.name_bytes, at, name) || !statics.add(name, i + 1)) return 0;
        }
        const bool static_match = statics.select(question).matched();
        DomainRoutes<16> routes;
        uint64_t referenced = 0;
        for (unsigned i = 0; i < c.domain_count; ++i) {
            const auto& r = c.domains[i];
            if ((r.flags & learned_domain) && static_match) continue;
            Name n;
            size_t at = 0;
            if (!Name::decode(r.name, r.name_bytes, at, n) || !routes.add(n, i + 1)) return 0;
            if (!(r.flags & learned_domain)) referenced |= r.servers;
        }
        const auto selected = routes.select(question);
        if (scoped)
            *scoped = selected.matched();
        if (!selected.matched())
            return ((uint64_t(1) << c.count) - 1) & ~referenced;
        uint64_t servers = 0;
        for (unsigned i = 0; i < c.domain_count; ++i)
            if (selected.rules & (uint64_t(1) << i))
                servers |= c.domains[i].servers;
        return servers;
    }

    bool has_ipv6() {
        pthread_mutex_lock(&mutex_);
        bool any = false;
        for (auto flag : ipv6_) any |= flag;
        pthread_mutex_unlock(&mutex_);
        return any;
    }

    void snapshot6(tunix_dns_config6& out) {
        pthread_mutex_lock(&mutex_);
        out = {};
        out.version = 2;
        out.size = sizeof(out);
        out.policy = config_;
        for (unsigned i = 0; i < config_.count; ++i) {
            out.families[i] = ipv6_[i] ? 10 : 2;
            memcpy(out.addresses6[i], addresses6_[i].bytes, 16);
        }
        pthread_mutex_unlock(&mutex_);
    }

    int replace6(tunix_dns_config6& input) {
        auto& c = input.policy;
        if (input.version != 2 || input.size != sizeof(input) || c.operation != 1 || !valid(c, &input)) return EINVAL;
        for (unsigned i = 0; i < 8; ++i) {
            if (i >= c.count && input.families[i]) return EINVAL;
            if (i >= c.count || input.families[i] != 10)
                for (auto byte : input.addresses6[i]) if (byte) return EINVAL;
        }
        pthread_mutex_lock(&mutex_);
        int error = 0;
        if (c.generation != config_.generation) error = EAGAIN;
        else if (config_.generation == UINT64_MAX) error = EOVERFLOW;
        else {
            config_ = c;
            config_.operation = 0;
            ++config_.generation;
            for (unsigned i = 0; i < 8; ++i) {
                ipv6_[i] = input.families[i] == 10;
                memcpy(addresses6_[i].bytes, input.addresses6[i], 16);
            }
            changed();
            c = config_;
        }
        pthread_mutex_unlock(&mutex_);
        return error;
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
            for (unsigned i = 0; i < 8; ++i) { ipv6_[i] = false; addresses6_[i] = {}; }
            config_.operation = 0;
            ++config_.generation;
            changed();
            c = config_;
        }
        pthread_mutex_unlock(&mutex_);
        return error;
    }
};
}

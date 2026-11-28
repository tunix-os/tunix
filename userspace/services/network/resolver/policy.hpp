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
private:
    pthread_mutex_t mutex_ = PTHREAD_MUTEX_INITIALIZER;
    tunix_dns_config config_{};
    uint64_t revision_ = 1;
    configuration::SharedArray<Server> learned_, learned6_;
    configuration::SharedArray<LearnedSuffix> suffixes6_;
    bool learned6_available_ = true;
    bool ipv6_[8]{};
    network::ipv6::Address addresses6_[8]{};

    template<class T> static bool equal(const configuration::SharedArray<T>& a,
                                       const configuration::SharedArray<T>& b) {
        if (a.size() != b.size())
            return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (!(a[i] == b[i]))
                return false;
        return true;
    }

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
        c.addresses = 0; // DNS wire extent. The legacy result ABI is bounded separately.
        c.targets = 8;
        c.groups = 8;
        c.waiters = 32;
        c.jobs_per_turn = c.events_per_turn = 4;
        c.scan_steps = 64;
        c.completions = 16;
        c.stops = 4;
        c.cache_entries = CachePolicy{}.entries;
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

    /** Per-owner immutable inputs. Static masks index the management ABI
     * entries only. Learned link identities can span any number of entries. */
    struct View {
        tunix_dns_config config{};
        Server statics[8]{};
        configuration::SharedArray<Server> v4, v6;
        configuration::SharedArray<LearnedSuffix> suffixes;
        bool v6_available = true;

        bool learned_enabled() const {
            bool explicit_default = false;
            return !Policy::select(config, Name{}, &explicit_default) && !explicit_default;
        }

        bool has_endpoints(const LearnedSuffix& suffix) const {
            for (const auto& server : v6)
                if (server.link == suffix.link && server.generation == suffix.generation)
                    return true;
            for (const auto& server : v4)
                if (server.link == suffix.link && server.generation == suffix.generation)
                    return true;
            return false;
        }

        const Name* best_learned(const Name& question) const {
            const Name* best = nullptr;
            unsigned depth = 0;
            for (const auto& suffix : suffixes) {
                if (!suffix.name.encloses(question))
                    continue;
                const auto specificity = labels(suffix.name);
                if ((!best || specificity > depth) && has_endpoints(suffix)) {
                    best = &suffix.name;
                    depth = specificity;
                }
            }
            return best;
        }

        bool scoped(const Name& question) const {
            bool static_match;
            Policy::select(config, question, &static_match);
            return static_match || (learned_enabled() && best_learned(question));
        }

        bool select(const Name& question, configuration::SharedArray<Server>& output,
                    bool& scoped) const {
            const auto mask = Policy::select(config, question, &scoped);
            configuration::Buffer<Server> matches;
            if (scoped || !learned_enabled()) {
                for (unsigned i = 0; i < config.count; ++i)
                    if ((mask & (uint64_t(1) << i)) && !matches.append(statics[i]))
                        return false;
            } else {
                const auto* best = best_learned(question);
                scoped = best != nullptr;
                if (!v6_available) {
                    // We cannot determine the authoritative learned scope until
                    // its replacement publishes. Static policy is independent.
                    output.reset();
                    return true;
                }
                if (!best && (!v4.size() || !v6.size())) {
                    output = v4.size() ? v4 : v6;
                    return true;
                }
                auto append = [&](const auto& servers) {
                    for (const auto& server : servers) {
                        if (best) {
                            bool match = false;
                            for (const auto& suffix : suffixes)
                                if (suffix.link == server.link && suffix.generation == server.generation &&
                                    suffix.name == *best) {
                                    match = true;
                                    break;
                                }
                            if (!match)
                                continue;
                        }
                        if (!matches.append(server))
                            return false;
                    }
                    return true;
                };
                if (!append(v4) || !append(v6))
                    return false;
            }
            return output.replace(static_cast<configuration::Buffer<Server>&&>(matches));
        }

        bool searches(configuration::Buffer<Name>& names) const {
            for (unsigned i = 0; i < config.domain_count; ++i) {
                const auto& route = config.domains[i];
                if (!(route.flags & TUNIX_DNS_DOMAIN_SEARCH))
                    continue;
                Name name;
                size_t at = 0;
                if (!Name::decode(route.name, route.name_bytes, at, name) || !names.append(name))
                    return false;
            }
            if (learned_enabled())
                for (const auto& suffix : suffixes) {
                    bool static_rule = false;
                    for (unsigned i = 0; i < config.domain_count; ++i) {
                        const auto& route = config.domains[i];
                        if (route.name_bytes != suffix.name.size())
                            continue;
                        size_t at = 0;
                        Name name;
                        if (Name::decode(route.name, route.name_bytes, at, name) &&
                            name == suffix.name) {
                            static_rule = true;
                            break;
                        }
                    }
                    if (!static_rule && has_endpoints(suffix) && !names.append(suffix.name))
                        return false;
                }
            return true;
        }
    };

    void effective(View& out) {
        View next;
        pthread_mutex_lock(&mutex_);
        next.config = config_;
        next.config.generation = __atomic_load_n(&revision_, __ATOMIC_RELAXED);
        for (unsigned i = 0; i < config_.count; ++i) {
            const auto& value = config_.servers[i];
            next.statics[i] = {value.address, value.port, value.interface_id, value.attachment};
            next.statics[i].ipv6 = ipv6_[i];
            next.statics[i].address6 = addresses6_[i];
        }
        next.v4 = learned_;
        next.v6 = learned6_;
        next.suffixes = suffixes6_;
        next.v6_available = learned6_available_;
        pthread_mutex_unlock(&mutex_);
        out = static_cast<View&&>(next);
    }

    void replace_learned(configuration::SharedArray<Server> learned) {
        configuration::SharedArray<Server> previous;
        pthread_mutex_lock(&mutex_);
        if (!equal(learned_, learned)) {
            // Keep the old publication alive until after dropping the mutex.
            previous = learned_;
            learned_ = learned;
            changed();
        }
        pthread_mutex_unlock(&mutex_);
    }

    void replace_learned6(configuration::SharedArray<Server> learned,
                          configuration::SharedArray<LearnedSuffix> suffixes) {
        configuration::SharedArray<Server> previous;
        configuration::SharedArray<LearnedSuffix> previous_suffixes;
        pthread_mutex_lock(&mutex_);
        if (!learned6_available_ || !equal(learned6_, learned) || !equal(suffixes6_, suffixes)) {
            previous = learned6_;
            previous_suffixes = suffixes6_;
            learned6_ = learned;
            suffixes6_ = suffixes;
            learned6_available_ = true;
            changed();
        }
        pthread_mutex_unlock(&mutex_);
    }

    void mark_learned6_unavailable() {
        pthread_mutex_lock(&mutex_);
        if (learned6_available_) {
            learned6_available_ = false;
            changed();
        }
        pthread_mutex_unlock(&mutex_);
    }

    static bool valid(const tunix_dns_config& c, const tunix_dns_config6* six = nullptr) {
        RetryPolicy r{c.timeout_ns,      c.retry_ns, c.retry_cap_ns,
                      c.backpressure_ns, c.rounds,   c.udp_payload};
        SelectionPolicy s{c.aliases, c.addresses, c.targets};
        if (c.count > 8 || c.reserved || !r.valid() || !s.valid() ||
            !c.jobs_per_turn || c.jobs_per_turn > 8 || !c.events_per_turn ||
            c.events_per_turn > 4 || !c.scan_steps || c.scan_steps > 256 || !c.completions ||
            c.completions > 256 || !c.stops || c.stops > 8 ||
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
        DomainRoutes<16> routes;
        uint64_t referenced = 0;
        for (unsigned i = 0; i < c.domain_count; ++i) {
            const auto& r = c.domains[i];
            Name n;
            size_t at = 0;
            if (!Name::decode(r.name, r.name_bytes, at, n) || !routes.add(n, i + 1))
                return 0;
            referenced |= r.servers;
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

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "owner.hpp"
#include "static_policy.hpp"
#include <tunix/network_management.h>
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
    tunix_dns_options options_{};
    StaticPolicy static_;
    uint64_t generation_ = 1, revision_ = 1;
    configuration::SharedArray<Server> learned_, learned6_;
    configuration::SharedArray<LearnedSuffix> suffixes6_;
    bool learned6_available_ = true;
    static constexpr auto scalar_bytes =
        offsetof(tunix_dns_config, servers) - offsetof(tunix_dns_config, timeout_ns);
    static_assert(scalar_bytes == offsetof(tunix_dns_options, ndots));

    static tunix_dns_options options(const tunix_dns_config& c) {
        tunix_dns_options out{};
        memcpy(&out, &c.timeout_ns, scalar_bytes);
        out.ndots = c.ndots;
        return out;
    }

    unsigned legacy_locked(tunix_dns_config& out, tunix_dns_config6* six) const {
        if (options_.dnssec || static_.urls.size())
            return EOPNOTSUPP;
        if (static_.servers.size() > 8 || static_.routes.size() > 16)
            return E2BIG;
        unsigned searches = 0;
        for (const auto& rule : static_.routes)
            searches += bool(rule.flags & TUNIX_DNS_DOMAIN_SEARCH);
        if (searches > 6)
            return E2BIG;
        out = {};
        memcpy(&out.timeout_ns, &options_, scalar_bytes);
        out.ndots = options_.ndots;
        out.generation = generation_;
        out.count = static_.servers.size();
        out.domain_count = static_.routes.size();
        for (unsigned i = 0; i < out.count; ++i) {
            const auto server = static_.upstream(i);
            out.servers[i] = server.scope;
            if (six) {
                six->families[i] = server.family;
                memcpy(six->addresses6[i], server.address6, 16);
            }
        }
        for (unsigned i = 0; i < out.domain_count; ++i) {
            const auto route = static_.suffix(i);
            auto& legacy = out.domains[i];
            legacy.name_bytes = route.name_bytes;
            legacy.flags = route.flags;
            memcpy(legacy.name, route.name, sizeof(legacy.name));
            for (unsigned j = 0; j < route.member_count; ++j)
                legacy.servers |= uint64_t(1) << static_.members[route.first_member + j];
        }
        return 0;
    }

    bool publish(StaticPolicy& next, const tunix_dns_options& options, uint64_t expected) {
        if (generation_ != expected || generation_ == UINT64_MAX)
            return false;
        auto previous = static_;
        static_ = next;
        next = static_cast<StaticPolicy&&>(previous);
        options_ = options;
        ++generation_;
        changed();
        return true;
    }

    template <class T>
    static bool equal(const configuration::SharedArray<T>& a,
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
        auto& c = options_;
        c.ndots = 1;
        c.timeout_ns = 5000000000ull;
        c.retry_ns = 500000000;
        c.retry_cap_ns = 2000000000;
        c.backpressure_ns = 10000000;
        c.rounds = 3;
        c.udp_payload = 1232;
        c.aliases = Answer::maximum_aliases;
        c.addresses = 0; // DNS wire extent. The legacy result ABI is bounded separately.
        c.targets = 0;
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

    unsigned snapshot(tunix_dns_config& out) {
        pthread_mutex_lock(&mutex_);
        const auto error = legacy_locked(out, nullptr);
        pthread_mutex_unlock(&mutex_);
        return error;
    }

    /** Per-owner immutable inputs. Static masks index the management ABI
     * entries only. Learned link identities can span any number of entries. */
    struct View {
        tunix_dns_options options{};
        uint64_t generation{};
        StaticPolicy statics;
        configuration::SharedArray<Server> v4, v6;
        configuration::SharedArray<LearnedSuffix> suffixes;
        bool v6_available = true;

        bool learned_enabled() const {
            return !statics.general.size() && !statics.match(Name{});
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
            return statics.match(question) || (learned_enabled() && best_learned(question));
        }

        bool select(const Name& question, configuration::SharedArray<Server>& output,
                    bool& scoped) const {
            const auto* route = statics.match(question);
            scoped = route != nullptr;
            if (route)
                return statics.select(*route, output);
            if (!learned_enabled()) {
                output = statics.general;
                return true;
            }
            configuration::Buffer<Server> matches;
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
                            if (suffix.link == server.link &&
                                suffix.generation == server.generation && suffix.name == *best) {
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
            return output.replace(static_cast<configuration::Buffer<Server>&&>(matches));
        }

        bool searches(configuration::Buffer<Name>& names) const {
            for (const auto& route : statics.routes)
                if ((route.flags & TUNIX_DNS_DOMAIN_SEARCH) && !names.append(route.name))
                    return false;
            if (learned_enabled())
                for (const auto& suffix : suffixes) {
                    bool static_rule = false;
                    for (const auto& route : statics.routes)
                        if (route.name == suffix.name) {
                            static_rule = true;
                            break;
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
        next.options = options_;
        next.generation = __atomic_load_n(&revision_, __ATOMIC_RELAXED);
        next.statics = static_;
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

    static bool valid(const tunix_dns_options& c) {
        RetryPolicy r{c.timeout_ns,      c.retry_ns, c.retry_cap_ns,
                      c.backpressure_ns, c.rounds,   c.udp_payload};
        SelectionPolicy s{c.aliases, c.addresses, c.targets};
        return !(c.reserved || c.dnssec > TU_DNSSEC_REQUIRE || (c.dnssec && !c.udp_payload) ||
                 c.ndots > 15 || !r.valid() || !s.valid() || !c.jobs_per_turn ||
                 c.jobs_per_turn > 8 || !c.events_per_turn || c.events_per_turn > 4 ||
                 !c.scan_steps || c.scan_steps > 256 || !c.completions || c.completions > 256 ||
                 !c.stops || c.stops > 8 || !c.reclaim_steps || c.reclaim_steps > 8192 ||
                 c.positive_ttl > 0x7fffffffu || c.negative_ttl > 0x7fffffffu);
    }

    /** Only checked on a new connect from the signed DNS transport.
     * Numeric address and port must both appear in the active HTTPS set. */
    bool permits_https(const socket::Message& message) {
        configuration::SharedArray<Server> servers;
        pthread_mutex_lock(&mutex_);
        servers = static_.servers;
        pthread_mutex_unlock(&mutex_);
        for (const auto& server : servers) {
            if (!server.https.size())
                continue;
            if (server.ipv6 && message.request.payload_bytes == sizeof(socket::Address6)) {
                socket::Address6 address{};
                memcpy(&address, message.data, sizeof(address));
                if (!address.scope && server.port == read16(address.port) &&
                    !memcmp(server.address6.bytes, address.address, 16))
                    return true;
            } else if (!server.ipv6 && message.request.payload_bytes == sizeof(socket::Address)) {
                socket::Address address{};
                memcpy(&address, message.data, sizeof(address));
                if (server.port == read16(address.port) &&
                    server.address == read32(address.address))
                    return true;
            }
        }
        return false;
    }

    bool has_ipv6() {
        pthread_mutex_lock(&mutex_);
        bool any = false;
        for (const auto& server : static_.servers)
            any |= server.ipv6;
        pthread_mutex_unlock(&mutex_);
        return any;
    }

    unsigned snapshot6(tunix_dns_config6& out) {
        pthread_mutex_lock(&mutex_);
        out = {};
        out.version = 2;
        out.size = sizeof(out);
        const auto error = legacy_locked(out.policy, &out);
        pthread_mutex_unlock(&mutex_);
        return error;
    }

    /** Read one page from an unchanged centrally configured policy. Learned
     * refreshes do not change its generation. */
    int dump(tunix_net_message& message) {
        auto& dump = message.resolver_dump;
        if (message.count || message.quiet_remaining_ns || dump.reserved ||
            dump.kind > TU_NET_DNS_HTTPS)
            return EINVAL;
        StaticPolicy policy;
        pthread_mutex_lock(&mutex_);
        const auto current = generation_;
        if (dump.kind == TU_NET_DNS_HEADER) {
            if (message.generation || message.cursor) {
                pthread_mutex_unlock(&mutex_);
                return EINVAL;
            }
            dump.header = {options_, uint32_t(static_.servers.size()),
                           uint32_t(static_.routes.size()), uint32_t(static_.members.size()),
                           uint32_t(static_.urls.size())};
            message.generation = current;
            pthread_mutex_unlock(&mutex_);
            return 0;
        }
        if (message.generation != current) {
            pthread_mutex_unlock(&mutex_);
            return EAGAIN;
        }
        policy = static_;
        pthread_mutex_unlock(&mutex_);

        auto page = [&](auto& records, size_t total, auto fetch) {
            const uint64_t start = message.cursor;
            if (start > total)
                return EINVAL;
            for (auto& record : records) {
                const auto index = start + message.count;
                if (index == total)
                    break;
                record = fetch(index);
                ++message.count;
            }
            message.cursor = start + message.count < total ? start + message.count : 0;
            return 0;
        };
        if (dump.kind == TU_NET_DNS_UPSTREAMS)
            return page(dump.upstreams, policy.servers.size(),
                        [&](size_t i) { return policy.upstream(i); });
        if (dump.kind == TU_NET_DNS_SUFFIXES)
            return page(dump.suffixes, policy.routes.size(),
                        [&](size_t i) { return policy.suffix(i); });
        if (dump.kind == TU_NET_DNS_HTTPS)
            return page(dump.https, policy.urls.size(), [&](size_t i) { return policy.urls[i]; });
        return page(dump.members, policy.members.size(),
                    [&](size_t i) { return policy.members[i]; });
    }

    template <class Admit>
    int replace_static(const void* bytes, size_t size, uint64_t expected, Admit admit) {
        if (!bytes || size < sizeof(tunix_dns_policy_header))
            return EINVAL;
        const auto& header = *static_cast<const tunix_dns_policy_header*>(bytes);
#if !TUNIX_DNS_SECURITY
        if (header.https_bytes || header.options.dnssec)
            return EOPNOTSUPP;
#endif
        if (!valid(header.options))
            return EINVAL;
        const auto servers = header.server_count, routes = header.route_count;
        if (servers > StaticPolicy::maximum_servers || routes > StaticPolicy::maximum_routes ||
            header.member_count > size_t(servers) * routes)
            return E2BIG;
        const auto server_bytes = servers * sizeof(tunix_dns_upstream);
        const auto route_bytes = routes * sizeof(tunix_dns_suffix);
        const auto member_bytes = header.member_count * sizeof(uint32_t);
        if (size != sizeof(header) + server_bytes + route_bytes + member_bytes + header.https_bytes)
            return EINVAL;
        const auto* upstreams = reinterpret_cast<const tunix_dns_upstream*>(&header + 1);
        const auto* suffixes = reinterpret_cast<const tunix_dns_suffix*>(upstreams + servers);
        const auto* members = reinterpret_cast<const uint32_t*>(suffixes + routes);
        StaticPolicy next;
        if (const auto error =
                next.prepare(upstreams, servers, suffixes, routes, members, header.member_count,
                             admit, reinterpret_cast<const uint8_t*>(members + header.member_count),
                             header.https_bytes))
            return error;
        pthread_mutex_lock(&mutex_);
        int error = generation_ == UINT64_MAX ? EOVERFLOW : EAGAIN;
        if (publish(next, header.options, expected))
            error = 0;
        pthread_mutex_unlock(&mutex_);
        return error;
    }

private:
    /** Decode fixed v1/v2 padding and masks once, then validate both old and
     * variable policies with the same endpoint and suffix admission. */
    static int prepare_legacy(const tunix_dns_config& c, const tunix_dns_config6* six,
                              StaticPolicy& next) {
        if (c.count > 8 || c.domain_count > 16 || !valid(options(c)) ||
            (six && (six->version != 2 || six->size != sizeof(*six))))
            return EINVAL;
        tunix_dns_upstream upstreams[8]{};
        tunix_dns_suffix suffixes[16]{};
        uint32_t indices[16 * 8];
        unsigned member_count = 0, searches = 0;
        for (unsigned i = 0; i < 8; ++i) {
            const auto& server = c.servers[i];
            if (six) {
                if (i >= c.count && six->families[i])
                    return EINVAL;
                if (i >= c.count || six->families[i] != 10)
                    for (auto byte : six->addresses6[i])
                        if (byte)
                            return EINVAL;
            }
            if (i >= c.count) {
                if (server.address || server.port || server.reserved || server.interface_id ||
                    server.attachment)
                    return EINVAL;
                continue;
            }
            upstreams[i].scope = server;
            upstreams[i].family = six ? six->families[i] : 2;
            if (six)
                memcpy(upstreams[i].address6, six->addresses6[i], 16);
        }
        const auto valid_members = (uint64_t(1) << c.count) - 1;
        for (unsigned i = 0; i < 16; ++i) {
            const auto& source = c.domains[i];
            if (i >= c.domain_count) {
                if (source.servers || source.name_bytes || source.flags)
                    return EINVAL;
                for (auto byte : source.name)
                    if (byte)
                        return EINVAL;
                continue;
            }
            if ((source.servers & ~valid_members) ||
                ((source.flags & TUNIX_DNS_DOMAIN_SEARCH) && ++searches > 6))
                return EINVAL;
            auto& target = suffixes[i];
            target.name_bytes = source.name_bytes;
            target.flags = source.flags;
            target.first_member = member_count;
            memcpy(target.name, source.name, sizeof(target.name));
            for (unsigned n = 0; n < c.count; ++n)
                if (source.servers & (uint64_t(1) << n))
                    indices[member_count++] = n;
            target.member_count = member_count - target.first_member;
        }
        return next.prepare(upstreams, c.count, suffixes, c.domain_count, indices, member_count,
                            [](const Server&) { return true; });
    }

public:
    static bool valid(const tunix_dns_config& c) {
        StaticPolicy checked;
        return !prepare_legacy(c, nullptr, checked);
    }

    int replace(tunix_dns_config& c, tunix_dns_config6* six = nullptr) {
        if (c.operation != 1)
            return EINVAL;
        StaticPolicy next;
        if (const auto error = prepare_legacy(c, six, next))
            return error;
        pthread_mutex_lock(&mutex_);
        int error = generation_ == UINT64_MAX ? EOVERFLOW : EAGAIN;
        if (publish(next, options(c), c.generation))
            error = legacy_locked(c, six);
        pthread_mutex_unlock(&mutex_);
        return error;
    }

    int replace6(tunix_dns_config6& input) {
        return replace(input.policy, &input);
    }
};
}

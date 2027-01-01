// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "domains.hpp"
#include "https.hpp"
#include "transaction.hpp"
#include "../configuration/shared_array.hpp"
#include <tunix/resolver.h>
#include <errno.h>

namespace network::resolver {
/** Validated static resolver routing. Each owner shares immutable control-plane
 * backing. Rule membership uses server ordinals so a route can span any
 * subject to the static policy's admission budget.
 */
class StaticPolicy {
public:
    // The centrally configured policy has systemd-resolved's manager budgets.
    // Learned state is a separate input scoped to link contributions.
    static constexpr unsigned maximum_servers = TUNIX_DNS_STATIC_SERVERS_MAX;
    static constexpr unsigned maximum_routes = TUNIX_DNS_STATIC_ROUTES_MAX;

    struct Route {
        Name name;
        uint32_t flags{}, first{}, count{};
    };

    configuration::SharedArray<Server> servers;
    configuration::SharedArray<Route> routes;
    configuration::SharedArray<uint32_t> members;
    configuration::SharedArray<Server> general;
    configuration::SharedArray<uint8_t> urls;

    static bool decode_name(const uint8_t* bytes, unsigned length, Name& result) {
        if (!length || length > 255)
            return false;
        for (unsigned at = 0; at < length;) {
            const unsigned n = bytes[at++];
            if (n > 63 || n > length - at)
                return false;
            if (!n) {
                size_t offset = 0;
                return at == length && Name::decode(bytes, length, offset, result);
            }
            at += n;
        }
        return false;
    }

    static Server endpoint(const tunix_dns_upstream& input) {
        Server server{input.scope.address, input.scope.port, input.scope.interface_id,
                      input.scope.attachment};
        server.ipv6 = input.family == 10;
        memcpy(server.address6.bytes, input.address6, sizeof(input.address6));
        return server;
    }

    tunix_dns_upstream upstream(unsigned index) const {
        const auto& server = servers[index];
        tunix_dns_upstream out{};
        out.scope = {server.address, server.port, 0, server.link, server.generation};
        out.family = server.ipv6 ? 10 : 2;
        out.https_bytes = server.https.size();
        memcpy(out.address6, server.address6.bytes, sizeof(out.address6));
        return out;
    }

    tunix_dns_suffix suffix(unsigned index) const {
        const auto& route = routes[index];
        tunix_dns_suffix out{};
        out.name_bytes = route.name.size();
        out.flags = route.flags;
        out.first_member = route.first;
        out.member_count = route.count;
        memcpy(out.name, route.name.data(), route.name.size());
        return out;
    }

    /** Validate a complete untrusted replacement before acquiring policy
     * publication exclusion. Input arrays remain sealed through this call. */
    template <class Admit>
    int prepare(const tunix_dns_upstream* upstreams, unsigned server_count,
                const tunix_dns_suffix* suffixes, unsigned route_count, const uint32_t* indices,
                unsigned member_count, Admit admit, const uint8_t* urls = nullptr,
                size_t url_bytes = 0) {
        if (server_count > maximum_servers || route_count > maximum_routes ||
            member_count > size_t(server_count) * route_count)
            return E2BIG;
        configuration::Buffer<Server> entries, defaults;
        configuration::Buffer<Route> rules;
        if (!entries.reserve(server_count) || !rules.reserve(route_count))
            return ENOMEM;
        size_t consumed = 0;
        for (unsigned i = 0; i < server_count; ++i) {
            const auto& input = upstreams[i];
            auto server = endpoint(input);
            if (const size_t bytes = input.https_bytes) {
                if (bytes > url_bytes - consumed || !urls ||
                    !https_host_length(urls + consumed, bytes))
                    return EINVAL;
                // A TLS connection must not silently discard a device binding.
                if (server.link)
                    return EOPNOTSUPP;
                if (!server.https.replace(urls + consumed, bytes))
                    return ENOMEM;
                consumed += bytes;
            }
            if ((input.family != 2 && input.family != 10) || input.scope.reserved ||
                !server.valid() || (!server.ipv6 && !server.address6.unspecified()))
                return EINVAL;
            for (const auto& previous : entries)
                if (previous == server)
                    return EINVAL;
            if (!admit(server))
                return EAGAIN;
            entries.append(server);
        }
        if (consumed != url_bytes)
            return EINVAL;
        unsigned used = 0;
        // Bitset represents only the validated manager admission budget.
        uint64_t referenced[(maximum_servers + 63) / 64]{};
        for (unsigned i = 0; i < route_count; ++i) {
            const auto& input = suffixes[i];
            Name name;
            if (input.flags & ~TUNIX_DNS_DOMAIN_SEARCH ||
                !decode_name(input.name, input.name_bytes, name) || input.first_member != used ||
                input.member_count > member_count - used)
                return EINVAL;
            for (const auto& rule : rules)
                if (rule.name == name)
                    return EINVAL;
            rules.append({name, input.flags, used, input.member_count});
            for (unsigned n = 0; n < input.member_count; ++n, ++used) {
                const auto ordinal = indices[used];
                if (ordinal >= server_count || (n && ordinal <= indices[used - 1]))
                    return EINVAL;
                if (n && bool(entries[ordinal].https.size()) !=
                             bool(entries[indices[used - 1]].https.size()))
                    return EINVAL;
                referenced[ordinal / 64] |= uint64_t(1) << (ordinal % 64);
            }
        }
        if (used != member_count)
            return EINVAL;
        for (unsigned i = 0; i < server_count; ++i) {
            if (referenced[i / 64] & (uint64_t(1) << (i % 64)))
                continue;
            if (defaults.count && bool(entries[i].https.size()) != bool(defaults[0].https.size()))
                return EINVAL;
            if (!defaults.append(entries[i]))
                return ENOMEM;
        }

        StaticPolicy next;
        if (!next.servers.replace(static_cast<configuration::Buffer<Server>&&>(entries)) ||
            !next.general.replace(static_cast<configuration::Buffer<Server>&&>(defaults)) ||
            !next.routes.replace(static_cast<configuration::Buffer<Route>&&>(rules)) ||
            !next.members.replace(indices, member_count) || !next.urls.replace(urls, url_bytes))
            return ENOMEM;
        *this = static_cast<StaticPolicy&&>(next);
        return 0;
    }

    const Route* match(const Name& question) const {
        const Route* best = nullptr;
        unsigned depth = 0;
        for (const auto& route : routes)
            if (route.name.encloses(question)) {
                const auto specificity = labels(route.name);
                if (!best || specificity > depth) {
                    best = &route;
                    depth = specificity;
                }
            }
        return best;
    }

    bool select(const Route& route, configuration::SharedArray<Server>& output) const {
        configuration::Buffer<Server> matched;
        if (!matched.reserve(route.count))
            return false;
        for (unsigned i = 0; i < route.count; ++i)
            matched.append(servers[members[route.first + i]]);
        return output.replace(static_cast<configuration::Buffer<Server>&&>(matched));
    }
};
}

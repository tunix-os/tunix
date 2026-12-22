// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../ipv6/discovery.hpp"

namespace network::autoconf {
/** Owner-confined RFC 8106 learned DNS. The advertising router is part of each
 * key: one router's zero lifetime cannot withdraw another router's publication.
 * Values expire independently of router/default-route and SLAAC lifetimes. */
class RouterDns {
    template <class T> struct Entry {
        ipv6::Address router;
        T value;
        uint64_t until{};
    };

    // Match systemd-networkd's NDISC admission counts. Count retained router
    // contributions for each kind on this link, independent of packet parsing.
    static constexpr size_t per_link = 64;
    configuration::Buffer<Entry<ipv6::Address>> servers_;
    configuration::Buffer<Entry<resolver::Name>> searches_;

    static uint64_t until(uint64_t now, uint32_t seconds) {
        const auto duration = uint64_t(seconds) * 1000000000;
        return seconds == UINT32_MAX || duration > UINT64_MAX - now ? UINT64_MAX : now + duration;
    }

    template <class T>
    static bool apply(configuration::Buffer<Entry<T>>& entries, ipv6::Address router,
                      const T& value, uint32_t lifetime, uint64_t now) {
        for (size_t i = 0; i < entries.count; ++i) {
            auto& entry = entries[i];
            if (!(entry.router == router && entry.value == value))
                continue;
            if (lifetime) {
                entry.until = until(now, lifetime);
                return false; // Same live contribution; only the timer changed.
            }
            for (size_t j = i + 1; j < entries.count; ++j)
                entries[j - 1] = entries[j];
            --entries.count;
            return true;
        }
        return lifetime && entries.count < per_link &&
               entries.append({router, value, until(now, lifetime)});
    }

    template <class T> static bool expire(configuration::Buffer<Entry<T>>& entries, uint64_t now) {
        size_t live = 0;
        for (const auto& entry : entries)
            if (now < entry.until)
                entries[live++] = entry;
        if (live == entries.count)
            return false;
        entries.count = live;
        if (!live)
            entries.clear();
        return true;
    }

public:
    bool advertise(ipv6::Address router, const ipv6::Discovery& message, uint64_t now) {
        bool changed = tick(now);
        for (const auto& item : message.dns)
            changed |= apply(servers_, router, item.address, item.lifetime, now);
        for (const auto& item : message.searches)
            changed |= apply(searches_, router, item.name, item.lifetime, now);
        return changed;
    }

    bool tick(uint64_t now) {
        const bool servers = expire(servers_, now);
        return expire(searches_, now) || servers;
    }

    uint64_t deadline() const {
        uint64_t next = UINT64_MAX;
        for (const auto& server : servers_)
            if (server.until < next)
                next = server.until;
        for (const auto& search : searches_)
            if (search.until < next)
                next = search.until;
        return next;
    }

    template <class Visit> void servers(uint64_t now, Visit visit) const {
        for (const auto& server : servers_)
            if (now < server.until)
                visit(server.value);
    }

    template <class Visit> void searches(uint64_t now, Visit visit) const {
        for (const auto& search : searches_)
            if (now < search.until)
                visit(search.value);
    }
};
}

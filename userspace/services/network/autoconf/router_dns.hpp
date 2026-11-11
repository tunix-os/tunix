#pragma once
#include "../ipv6/discovery.hpp"

namespace network::autoconf {
/** Owner-confined RFC 8106 learned DNS. The advertising router is part of each
 * key: one router's zero lifetime cannot withdraw another router's publication.
 * Values expire independently of router/default-route and SLAAC lifetimes. */
class RouterDns {
public:
    struct Server {
        ipv6::Address router, address;
        uint64_t until{};
    };

    struct Search {
        ipv6::Address router;
        resolver::Name name;
        uint64_t until{};
    };

private:
    Server servers_[8]{};
    Search searches_[6]{};

    static uint64_t until(uint64_t now, uint32_t seconds) {
        return seconds == UINT32_MAX ? UINT64_MAX : now + uint64_t(seconds) * 1000000000;
    }

public:
    bool advertise(ipv6::Address router, const ipv6::Discovery& message, uint64_t now) {
        bool changed = false;
        for (unsigned i = 0; i < message.dns_count; ++i) {
            const auto& item = message.dns[i];
            Server* slot = nullptr;
            for (auto& server : servers_)
                if (server.until && server.router == router && server.address == item.address) {
                    slot = &server;
                    break;
                }
            if (!slot && item.lifetime)
                for (auto& server : servers_)
                    if (server.until <= now) {
                        slot = &server;
                        break;
                    }
            if (slot) {
                changed |= !(slot->until > now) || !item.lifetime;
                *slot = {router, item.address, until(now, item.lifetime)};
            }
        }
        for (unsigned i = 0; i < message.search_count; ++i) {
            const auto& item = message.searches[i];
            Search* slot = nullptr;
            for (auto& search : searches_)
                if (search.until && search.router == router && search.name == item.name) {
                    slot = &search;
                    break;
                }
            if (!slot && item.lifetime)
                for (auto& search : searches_)
                    if (search.until <= now) {
                        slot = &search;
                        break;
                    }
            if (slot) {
                changed |= !(slot->until > now) || !item.lifetime;
                *slot = {router, item.name, until(now, item.lifetime)};
            }
        }
        return changed;
    }

    bool tick(uint64_t now) {
        bool changed = false;
        for (auto& server : servers_)
            if (server.until && now >= server.until) {
                server = {};
                changed = true;
            }
        for (auto& search : searches_)
            if (search.until && now >= search.until) {
                search = {};
                changed = true;
            }
        return changed;
    }

    uint64_t deadline() const {
        uint64_t next = UINT64_MAX;
        for (const auto& server : servers_)
            if (server.until && server.until < next)
                next = server.until;
        for (const auto& search : searches_)
            if (search.until && search.until < next)
                next = search.until;
        return next;
    }

    template <class Visit> void servers(uint64_t now, Visit visit) const {
        for (const auto& server : servers_)
            if (now < server.until)
                visit(server.address);
    }

    template <class Visit> void searches(uint64_t now, Visit visit) const {
        for (const auto& search : searches_)
            if (now < search.until)
                visit(search.name);
    }
};
}

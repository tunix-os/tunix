// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "discovery.hpp"

namespace network::ipv6 {
/** Per-link host configuration owned by one logical worker. Address lifetimes
 * and on-link prefixes are separate: an IA_NA address does not imply a /64.
 * Tentative and duplicate addresses are never eligible for application output. */
class Configuration {
public:
    static constexpr uint64_t second = 1000000000, never = UINT64_MAX;
    enum class State { empty, tentative, preferred, deprecated, duplicate };
    enum class Origin { link, manual, slaac, dhcp };

    struct Local {
        Address address;
        State state{};
        Origin origin{};
        uint8_t prefix{};
        uint64_t preferred = never, valid = never, probe_at = never;
        bool probed{};

        bool usable() const {
            return state == State::preferred || state == State::deprecated;
        }
    };

    struct OnLink {
        Address address;
        unsigned prefix{};
        uint64_t until{};
    };

    struct Router {
        Address address;
        uint64_t until{};
        int preference{};
    };

    // Linux max_addresses defaults to 16 and gates automatic SLAAC additions.
    static constexpr size_t default_slaac_address_limit = 16;

private:
    network::configuration::Buffer<Local> locals_;
    network::configuration::Buffer<OnLink> prefixes_;
    network::configuration::Buffer<Router> routers_;

    struct Route {
        bool active{};
        Address network, gateway;
        unsigned prefix{}, metric{};
    };

    network::configuration::Buffer<Route> routes_;

    internet::Mac mac_;
    uint64_t solicit_at_ = never;
    unsigned solicit_count_{};
    bool managed_{}, other_{};
    unsigned mtu_ = 1500, hop_limit_ = 64;

    static uint64_t until(uint64_t now, uint32_t lifetime) {
        return lifetime == UINT32_MAX ? never : now + uint64_t(lifetime) * second;
    }

    template <class T>
    static void copy_records(network::configuration::Buffer<T>& to,
                             const network::configuration::Buffer<T>& from) {
        if (from.count)
            memcpy(to.entries, from.entries, from.count * sizeof(T));
        to.count = from.count;
    }

public:
    /** Replace a snapshot only after securing backing for all its tables. */
    bool copy_from(const Configuration& from) {
        if (this == &from)
            return true;
        if (!locals_.reserve(from.locals_.count) || !prefixes_.reserve(from.prefixes_.count) ||
            !routers_.reserve(from.routers_.count) || !routes_.reserve(from.routes_.count))
            return false;
        copy_records(locals_, from.locals_);
        copy_records(prefixes_, from.prefixes_);
        copy_records(routers_, from.routers_);
        copy_records(routes_, from.routes_);
        mac_ = from.mac_;
        solicit_at_ = from.solicit_at_;
        solicit_count_ = from.solicit_count_;
        managed_ = from.managed_;
        other_ = from.other_;
        mtu_ = from.mtu_;
        hop_limit_ = from.hop_limit_;
        return true;
    }

    bool initialize(internet::Mac mac, uint64_t now, uint32_t random) {
        *this = Configuration{};
        mac_ = mac;
        if (!mac.unicast())
            return true;
        // RFC 4862 initial delay reduces simultaneous-host DAD collisions.
        if (!add(link_local(mac), 64, Origin::link, never, never, now + random % second))
            return false;
        solicit_at_ = now + random % second;
        return true;
    }

    Local* find(Address address) {
        for (auto& local : locals_)
            if (local.state != State::empty && local.address == address)
                return &local;
        return nullptr;
    }

    const Local* find(Address address) const {
        return const_cast<Configuration*>(this)->find(address);
    }

    bool add(Address address, unsigned prefix, Origin origin, uint64_t preferred, uint64_t valid,
             uint64_t now, size_t slaac_limit = default_slaac_address_limit) {
        if (!address.unicast() || address.loopback() || prefix > 128 || preferred > valid)
            return false;
        auto* local = find(address);
        if (local && local->origin != origin)
            return false;
        if (!local) {
            size_t active = 0;
            for (auto& candidate : locals_) {
                if (candidate.state == State::empty) {
                    if (!local)
                        local = &candidate;
                } else
                    ++active;
            }
            if (origin == Origin::slaac && slaac_limit && active >= slaac_limit)
                return false;
            if (!local) {
                if (!locals_.append({}))
                    return false;
                local = &locals_[locals_.count - 1];
            }
        }
        if (local->state == State::empty) {
            local->address = address;
            local->state = State::tentative;
            local->probe_at = now;
            local->origin = origin;
            local->prefix = prefix;
        }
        local->preferred = preferred;
        local->valid = valid;
        if (local->usable())
            local->state = now < preferred ? State::preferred : State::deprecated;
        return true;
    }

    bool remove(Address address, Origin origin) {
        auto* local = find(address);
        if (!local || local->origin != origin)
            return false;
        *local = {};
        return true;
    }

    bool accepts(Address destination, bool tentative = false) const {
        if (destination == all_nodes)
            return true;
        for (const auto& local : locals_) {
            if (local.usable() && destination == local.address)
                return true;
            if ((local.usable() || (tentative && local.state == State::tentative)) &&
                destination == local.address.solicited_node())
                return true;
        }
        return false;
    }

    /** A validated peer's NS/NA naming a tentative address fails DAD. The link
     * adapter rejects locally originated Ethernet loopback before this call. */
    bool duplicate(const Discovery& message) {
        if (message.type != 135 && message.type != 136)
            return false;
        auto* local = find(message.target);
        if (!local || local->state != State::tentative)
            return false;
        local->state = State::duplicate;
        local->probe_at = never;
        return true;
    }

    /** RA options are independent lifetime publications. RFC 4862's two-hour
     * protection applies only to unauthenticated SLAAC valid-lifetime reduction;
     * preferred lifetime can deprecate immediately. L=0 does not revoke an
     * existing on-link prefix. Default-router lifetime is independent of PIOs. */
    bool advertise(Address source, const Discovery& message, uint64_t now,
                   size_t slaac_limit = default_slaac_address_limit) {
        if (message.type != 134 || !source.link_local())
            return false;
        managed_ = message.managed;
        other_ = message.other;
        solicit_at_ = never;
        if (message.current_hop_limit)
            hop_limit_ = message.current_hop_limit;
        if (message.mtu >= minimum_mtu && message.mtu <= 1500)
            mtu_ = message.mtu;
        Router* router = nullptr;
        for (auto& entry : routers_)
            if (entry.until && entry.address == source) {
                router = &entry;
                break;
            }
        if (!router && message.router_lifetime)
            for (auto& entry : routers_)
                if (entry.until <= now) {
                    router = &entry;
                    break;
                }
        if (!router && message.router_lifetime && routers_.append({}))
            router = &routers_[routers_.count - 1];
        if (router)
            *router = {source, until(now, message.router_lifetime), message.preference};
        for (const auto& prefix : message.prefixes) {
            if (prefix.on_link) {
                OnLink* slot = nullptr;
                for (auto& entry : prefixes_)
                    if (entry.until && entry.address == prefix.address &&
                        entry.prefix == prefix.length) {
                        slot = &entry;
                        break;
                    }
                if (!slot && prefix.valid)
                    for (auto& entry : prefixes_)
                        if (entry.until <= now) {
                            slot = &entry;
                            break;
                        }
                if (!slot && prefix.valid && prefixes_.append({}))
                    slot = &prefixes_[prefixes_.count - 1];
                if (slot)
                    *slot = {prefix.address, prefix.length, until(now, prefix.valid)};
            }
            if (!prefix.autonomous || prefix.length != 64)
                continue;
            Address address = prefix.address;
            const auto iid = link_local(mac_);
            memcpy(address.bytes + 8, iid.bytes + 8, 8);
            auto* local = find(address);
            if (local && local->origin != Origin::slaac)
                continue;
            uint64_t valid = until(now, prefix.valid);
            if (local) {
                const uint64_t two_hours = 7200 * second;
                const auto remaining = local->valid > now ? local->valid - now : 0;
                const auto offered = valid == never ? never : valid - now;
                if (offered <= two_hours && offered <= remaining)
                    valid = remaining <= two_hours ? local->valid : now + two_hours;
            } else if (!prefix.valid)
                continue;
            (void)add(address, 64, Origin::slaac, until(now, prefix.preferred), valid, now,
                      slaac_limit);
        }
        return true;
    }

    bool on_link(Address destination, uint64_t now) const {
        if (destination.link_local())
            return true;
        for (const auto& prefix : prefixes_)
            if (now < prefix.until && destination.matches(prefix.address, prefix.prefix))
                return true;
        for (const auto& local : locals_)
            if (local.usable() && now < local.valid && local.origin == Origin::manual &&
                destination.matches(local.address, local.prefix))
                return true;
        return false;
    }

    template <class Predicate> void remove_if(Origin origin, Predicate predicate) {
        for (auto& local : locals_)
            if (local.state != State::empty && local.origin == origin && predicate(local))
                local = {};
    }

    void clear_manual() {
        remove_if(Origin::manual, [](const Local&) { return true; });
        routes_.count = 0;
    }

    bool edit_route(Address network, unsigned prefix, Address gateway, unsigned metric,
                    bool remove) {
        if (prefix > 128 || network.network(prefix) != network || network.multicast() ||
            (!gateway.unspecified() && (!gateway.unicast() || gateway.loopback())))
            return false;
        Route* selected = nullptr;
        for (auto& route : routes_)
            if (route.active && route.network == network && route.prefix == prefix &&
                route.gateway == gateway) {
                selected = &route;
                break;
            }
        if (remove) {
            if (!selected)
                return false;
            *selected = {};
            return true;
        }
        if (!selected)
            for (auto& route : routes_)
                if (!route.active) {
                    selected = &route;
                    break;
                }
        if (!selected)
            return routes_.append({true, network, gateway, prefix, metric});
        *selected = {true, network, gateway, prefix, metric};
        return true;
    }

    /** Return the best route on this link, with optional ranking for a caller
     * comparing admitted links. Longest prefix wins before metric. */
    bool route(Address destination, Address& next, uint64_t now, unsigned* prefix_length = nullptr,
               unsigned* metric = nullptr) const {
        if (destination.multicast() || destination.link_local()) {
            next = destination;
            if (prefix_length)
                *prefix_length = 128;
            if (metric)
                *metric = 0;
            return true;
        }
        int best_prefix = -1;
        unsigned best_metric = UINT32_MAX;
        auto choose = [&](unsigned prefix, unsigned metric, Address gateway) {
            if (int(prefix) > best_prefix || (int(prefix) == best_prefix && metric < best_metric)) {
                best_prefix = prefix;
                best_metric = metric;
                next = gateway.unspecified() ? destination : gateway;
            }
        };
        for (const auto& prefix : prefixes_)
            if (now < prefix.until && destination.matches(prefix.address, prefix.prefix))
                choose(prefix.prefix, 0, {});
        for (const auto& local : locals_)
            if (local.usable() && now < local.valid && local.origin == Origin::manual &&
                destination.matches(local.address, local.prefix))
                choose(local.prefix, 0, {});
        for (const auto& route : routes_)
            if (route.active && destination.matches(route.network, route.prefix))
                choose(route.prefix, route.metric, route.gateway);
        for (const auto& router : routers_)
            if (now < router.until)
                choose(0, unsigned(1025 - router.preference), router.address);
        if (best_prefix < 0)
            return false;
        if (prefix_length)
            *prefix_length = unsigned(best_prefix);
        if (metric)
            *metric = best_metric;
        return true;
    }

    void solicit(uint64_t now) {
        solicit_count_ = 0;
        solicit_at_ = now;
    }

    template <class Visit> void visit_routes(uint64_t now, Visit visit) const {
        for (const auto& prefix : prefixes_)
            if (now < prefix.until)
                visit(prefix.address, prefix.prefix, Address{}, 0u, prefix.until, true);
        for (const auto& router : routers_)
            if (now < router.until)
                visit(Address{}, 0u, router.address, unsigned(1025 - router.preference),
                      router.until, true);
        for (const auto& route : routes_)
            if (route.active)
                visit(route.network, route.prefix, route.gateway, route.metric, never, false);
    }

    /** RFC 6724's relevant single-interface rules: avoid deprecated addresses,
     * respect destination scope and prefer the longest matching prefix. */
    bool source(Address destination, Address& selected, uint64_t now = 0) const {
        const Local* best = nullptr;
        const bool link = destination.link_local() ||
                          (destination.multicast() && destination.multicast_scope() <= 2);
        for (const auto& local : locals_) {
            if (!local.usable() || now >= local.valid || local.address.link_local() != link)
                continue;
            if (!best || (best->state == State::deprecated && local.state == State::preferred) ||
                (best->state == local.state && local.address.common_prefix(destination) >
                                                   best->address.common_prefix(destination)))
                best = &local;
        }
        if (!best)
            return false;
        selected = best->address;
        return true;
    }

    template <class Probe, class Solicit, class Changed>
    void tick(uint64_t now, Probe probe, Solicit solicit, Changed changed) {
        for (auto& local : locals_) {
            if (local.state == State::empty)
                continue;
            if (now >= local.valid) {
                local = {};
                changed();
                continue;
            }
            if (local.state == State::tentative && now >= local.probe_at) {
                if (!local.probed) {
                    // Backpressure keeps the candidate tentative; it cannot
                    // silently count an unsent probe as a successful DAD round.
                    if (probe(local.address)) {
                        local.probed = true;
                        local.probe_at = now + second;
                    } else
                        local.probe_at = now + second / 100;
                } else {
                    local.state = now < local.preferred ? State::preferred : State::deprecated;
                    local.probe_at = never;
                    changed();
                }
            }
            if (local.state == State::preferred && now >= local.preferred) {
                local.state = State::deprecated;
                changed();
            }
        }
        if (now >= solicit_at_) {
            Address source_address;
            if (source(all_routers, source_address) && solicit(source_address)) {
                ++solicit_count_;
                solicit_at_ = solicit_count_ < 3 ? now + 4 * second : never;
            } else
                solicit_at_ = now + second / 10;
        }
        for (auto& router : routers_)
            if (router.until && now >= router.until) {
                router = {};
                changed();
            }
        for (auto& prefix : prefixes_)
            if (prefix.until && now >= prefix.until) {
                prefix = {};
                changed();
            }
    }

    uint64_t deadline() const {
        uint64_t out = solicit_at_;
        auto include = [&](uint64_t at) {
            if (at < out)
                out = at;
        };
        for (const auto& local : locals_) {
            if (local.state == State::empty)
                continue;
            include(local.valid);
            if (local.state == State::tentative)
                include(local.probe_at);
            if (local.state == State::preferred)
                include(local.preferred);
        }
        for (const auto& router : routers_)
            if (router.until)
                include(router.until);
        for (const auto& prefix : prefixes_)
            if (prefix.until)
                include(prefix.until);
        return out;
    }

    template <class Visit> void visit(Visit visit) const {
        for (const auto& local : locals_)
            if (local.state != State::empty)
                visit(local);
    }

    bool managed() const {
        return managed_;
    }

    bool other() const {
        return other_;
    }

    unsigned mtu() const {
        return mtu_;
    }

    unsigned hop_limit() const {
        return hop_limit_;
    }
};
}

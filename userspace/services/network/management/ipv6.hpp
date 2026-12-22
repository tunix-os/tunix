// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../ipv6/controller.hpp"
#include <tunix/network_management.h>
#include <errno.h>

namespace network::management {
/** IPv6 configuration record validation is independent of mutation authority.
 * Runtime pauses owners and checks exact interface/generation before calling.
 * Only manual addresses/routes can be removed by these record operations. */
template <class Controller>
unsigned replace_ipv6(const tunix_net_ipv6_record* records, size_t count, uint64_t interface_id,
                      uint64_t attachment, unsigned mode, Controller& controller, uint64_t now) {
    using Config = network::ipv6::Configuration;
    Config candidate;
    if (!candidate.copy_from(controller.configuration()))
        return ENOMEM;
    candidate.clear_manual();
    for (unsigned pass = 0; pass < 2; ++pass)
        for (size_t i = 0; i < count; ++i) {
            const auto& record = records[i];
            if (record.interface_id != interface_id || record.attachment != attachment ||
                record.flags || record.preferred_until || record.valid_until || record.mtu ||
                record.reserved || record.prefix > 128)
                return EINVAL;
            network::ipv6::Address address, gateway;
            memcpy(address.bytes, record.address, 16);
            memcpy(gateway.bytes, record.gateway, 16);
            if (record.kind == TU_NET_ADDRESS) {
                if (!gateway.unspecified() || record.metric || !address.unicast() ||
                    address.loopback())
                    return EINVAL;
                if (!pass && !candidate.add(address, record.prefix, Config::Origin::manual,
                                            Config::never, Config::never, now))
                    return ENOSPC;
            } else if (record.kind == TU_NET_ROUTE) {
                if (address.network(record.prefix) != address || address.multicast() ||
                    address.loopback() ||
                    (!gateway.unspecified() && (!gateway.unicast() || gateway.loopback())))
                    return EINVAL;
                if (pass) {
                    bool on_link = gateway.unspecified() || candidate.on_link(gateway, now);
                    candidate.visit([&](const Config::Local& local) {
                        if (local.origin == Config::Origin::manual &&
                            gateway.matches(local.address, local.prefix))
                            on_link = true;
                    });
                    if (!on_link || !candidate.edit_route(address, record.prefix, gateway,
                                                          record.metric, false))
                        return EINVAL;
                }
            } else
                return EINVAL;
        }
    return controller.replace_manual(static_cast<Config&&>(candidate), mode, now) ? 0 : EBUSY;
}

template <class Controller>
unsigned edit_ipv6(tunix_net_ipv6& request, Controller& controller, uint64_t now) {
    using Config = network::ipv6::Configuration;
    const auto operation = request.operation;
    if (operation == TU_NET_IPV6_REPLACE_MANUAL) {
        if (request.mode > TU_NET_DHCP6_ADDRESSES ||
            request.count > sizeof(request.records) / sizeof(request.records[0]))
            return EINVAL;
        return replace_ipv6(request.records, request.count, request.interface_id,
                            request.attachment, request.mode, controller, now);
    }
    if (operation >= TU_NET_IPV6_DHCP_MODE) {
        if (request.count)
            return EINVAL;
        if (operation == TU_NET_IPV6_DHCP_MODE)
            return controller.set_mode(request.mode, now) ? 0 : EBUSY;
        if (operation == TU_NET_IPV6_DHCP_RENEW)
            return controller.renew(now) ? 0 : EBUSY;
        if (operation == TU_NET_IPV6_DHCP_RELEASE)
            return controller.release(now) ? 0 : EBUSY;
        return EINVAL;
    }
    if (request.count != 1)
        return EINVAL;
    const auto& record = request.records[0];
    if (record.interface_id != request.interface_id || record.attachment != request.attachment ||
        record.flags || record.preferred_until || record.valid_until || record.mtu ||
        record.reserved)
        return EINVAL;
    network::ipv6::Address address, gateway;
    memcpy(address.bytes, record.address, 16);
    memcpy(gateway.bytes, record.gateway, 16);
    auto& config = controller.configuration();
    if (operation == TU_NET_IPV6_ADDRESS_ADD || operation == TU_NET_IPV6_ADDRESS_DELETE) {
        if (record.kind != TU_NET_ADDRESS || !gateway.unspecified() || record.metric ||
            record.prefix > 128 || !address.unicast() || address.loopback())
            return EINVAL;
        if (operation == TU_NET_IPV6_ADDRESS_DELETE)
            return config.remove(address, Config::Origin::manual) ? 0 : EADDRNOTAVAIL;
        return config.add(address, record.prefix, Config::Origin::manual, Config::never,
                          Config::never, now)
                   ? 0
                   : ENOSPC;
    }
    if (operation == TU_NET_IPV6_ROUTE_ADD || operation == TU_NET_IPV6_ROUTE_DELETE) {
        if (record.kind != TU_NET_ROUTE || record.prefix > 128 ||
            address.network(record.prefix) != address || address.multicast() ||
            address.loopback() || (!gateway.unspecified() && !config.on_link(gateway, now)))
            return EINVAL;
        return config.edit_route(address, record.prefix, gateway, record.metric,
                                 operation == TU_NET_IPV6_ROUTE_DELETE)
                   ? 0
                   : EINVAL;
    }
    return EINVAL;
}

/** Append paged, value-only IPv6 observations. Cursor counts records, never
 * exposes backing pointers. Runtime pins one immutable configuration generation. */
template <class Emit>
void inspect_ipv6(const network::ipv6::Configuration& config, uint64_t interface,
                  uint64_t attachment, uint64_t now, Emit emit) {
    config.visit([&](const network::ipv6::Configuration::Local& local) {
        tunix_net_ipv6_record record{};
        record.interface_id = interface;
        record.attachment = attachment;
        record.kind = TU_NET_ADDRESS;
        record.flags = unsigned(local.state) | unsigned(local.origin) << 8;
        memcpy(record.address, local.address.bytes, 16);
        record.prefix = local.prefix;
        record.mtu = config.mtu();
        record.preferred_until = local.preferred;
        record.valid_until = local.valid;
        emit(record);
    });
    config.visit_routes(now, [&](network::ipv6::Address address, unsigned prefix,
                                 network::ipv6::Address gateway, unsigned metric, uint64_t until,
                                 bool learned) {
        tunix_net_ipv6_record record{};
        record.interface_id = interface;
        record.attachment = attachment;
        record.kind = TU_NET_ROUTE;
        record.flags = learned ? TUNIX_NET_LEARNED : 0;
        memcpy(record.address, address.bytes, 16);
        memcpy(record.gateway, gateway.bytes, 16);
        record.prefix = prefix;
        record.metric = metric;
        record.valid_until = until;
        record.mtu = config.mtu();
        emit(record);
    });
}
}

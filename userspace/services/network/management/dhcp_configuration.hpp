// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "configuration.hpp"
#include "../autoconf/dhcp4_lease.hpp"

namespace network::management {
inline bool dhcp_enabled(const Configuration& config, unsigned device) {
    const auto* link = config.link(device + 2);
    return link &&
           (link->flags & (TUNIX_NET_UP | TUNIX_NET_DHCP)) == (TUNIX_NET_UP | TUNIX_NET_DHCP);
}

/** Compose the static record set and current lease contributions. Check both
 * through the ordinary topology validator before any publication. */
inline int with_leases(const Configuration& base, const autoconf::dhcp4::Lease* leases,
                       unsigned devices, Configuration& out) {
    if ((devices && !leases) || base.records.count < uint64_t(devices) + 2)
        return EINVAL;
    configuration::Buffer<tunix_net_record> records;
    configuration::Buffer<uint16_t> mtu;
    if (!records.reserve(base.records.count) || !mtu.reserve(devices))
        return ENOMEM;
    for (const auto& record : base.records)
        if (!records.append(record))
            return ENOMEM;
    for (unsigned i = 0; i < devices; ++i)
        if (!mtu.append(0))
            return ENOMEM;
    for (unsigned i = 0; i < devices; ++i) {
        const auto& lease = leases[i];
        if (!lease.address || !dhcp_enabled(base, i))
            continue;
        const auto& link = *base.link(i + 2);
        if (lease.mtu && lease.mtu <= link.mtu)
            mtu[i] = lease.mtu;
        tunix_net_record address{};
        address.kind = TU_NET_ADDRESS;
        address.interface_id = link.interface_id;
        address.attachment = link.attachment;
        address.address = lease.address;
        address.prefix = lease.prefix;
        if (!records.append(address))
            return ENOMEM;

        auto route = [&](uint32_t network, unsigned prefix, uint32_t gateway, unsigned metric) {
            for (const auto& r : records) {
                if (r.kind == TU_NET_ROUTE && r.interface_id == link.interface_id &&
                    r.address == network && r.prefix == prefix && r.gateway == gateway)
                    return true;
            }
            tunix_net_record value{};
            value.kind = TU_NET_ROUTE;
            value.interface_id = link.interface_id;
            value.attachment = link.attachment;
            value.address = network;
            value.prefix = prefix;
            value.gateway = gateway;
            value.metric = metric;
            return records.append(value);
        };
        if (!route(lease.address & internet::prefix_mask(lease.prefix), lease.prefix, 0, 0))
            return ENOMEM;
        for (size_t r = 0; r < lease.routes.size(); ++r) {
            const auto& v = lease.routes[r];
            if (!route(v.network, v.prefix, v.gateway, 1024 + r))
                return ENOMEM;
        }
    }
    const auto error =
        Configuration::prepare(records.entries, records.count, base, devices, out, mtu.entries);
    if (!error)
        for (size_t i = base.records.count; i < out.records.count; ++i)
            out.records[i].flags = TUNIX_NET_LEARNED;
    return error;
}
}

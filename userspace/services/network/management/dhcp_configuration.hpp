#pragma once
#include "configuration.hpp"
#include "../autoconf/dhcp4_lease.hpp"

namespace network::management {
inline bool dhcp_enabled(const Configuration& config, unsigned device) {
    const auto* link = config.link(device + 2);
    return link && (link->flags & (TUNIX_NET_UP | TUNIX_NET_DHCP)) ==
                       (TUNIX_NET_UP | TUNIX_NET_DHCP);
}

/** Compose the static record set and current lease contributions. Check both
 * through the ordinary topology validator before any publication. */
inline int with_leases(const Configuration& base, const autoconf::dhcp4::Lease (&leases)[2],
                       unsigned devices, Configuration& out) {
    tunix_net_message message{};
    message.count = base.count;
    memcpy(message.records, base.records, sizeof(base.records));
    uint16_t mtu[2]{};
    bool learned[64]{};
    for (unsigned i = 0; i < devices; ++i) {
        const auto& lease = leases[i];
        if (!lease.address || !dhcp_enabled(base, i))
            continue;
        const auto& link = *base.link(i + 2);
        if (lease.mtu && lease.mtu <= link.mtu)
            mtu[i] = lease.mtu;
        auto append = [&](const tunix_net_record& record) {
            if (message.count == 64)
                return false;
            learned[message.count] = true;
            message.records[message.count++] = record;
            return true;
        };
        tunix_net_record address{};
        address.kind = TU_NET_ADDRESS;
        address.interface_id = link.interface_id;
        address.attachment = link.attachment;
        address.address = lease.address;
        address.prefix = lease.prefix;
        if (!append(address))
            return ENOSPC;

        auto route = [&](uint32_t network, unsigned prefix, uint32_t gateway, unsigned metric) {
            for (unsigned n = 0; n < message.count; ++n) {
                const auto& r = message.records[n];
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
            return append(value);
        };
        if (!route(lease.address & internet::prefix_mask(lease.prefix), lease.prefix, 0, 0))
            return ENOSPC;
        for (unsigned r = 0; r < lease.route_count; ++r) {
            const auto& v = lease.routes[r];
            if (!route(v.network, v.prefix, v.gateway, 1024 + r))
                return ENOSPC;
        }
    }
    const auto error = Configuration::prepare(message, base, devices, out, mtu);
    if (!error)
        for (unsigned i = 0; i < out.count; ++i)
            if (learned[i])
                out.records[i].flags = TUNIX_NET_LEARNED;
    return error;
}
}

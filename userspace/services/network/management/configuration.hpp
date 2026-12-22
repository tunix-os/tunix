// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../internet/owner.hpp"
#include <tunix/network_management.h>
#include <errno.h>
#include <string.h>

namespace network::management {
/** Private immutable configuration prepared outside packet workers. The native
 * transport page is independent of the live record store. Only exact admitted
 * attachments are eligible; records never create authority.
 */
struct Configuration {
    static constexpr size_t page_capacity =
        sizeof(tunix_net_message::records) / sizeof(tunix_net_record);
    configuration::Buffer<tunix_net_record> records;
    internet::Owner::Routes routes;
    bool loopback = true;

    const tunix_net_record* link(uint64_t id) const {
        for (const auto& record : records)
            if (record.kind == TU_NET_LINK && record.interface_id == id)
                return &record;
        return nullptr;
    }

    internet::InterfaceAddress primary(unsigned device) const {
        const auto* record = link(uint64_t(device) + 2);
        if (record) {
            const auto* address = routes.primary({1, record->interface_id, record->attachment});
            if (address)
                return *address;
        }
        return {};
    }

    /** Validate an entire replacement, leaving output untouched on failure.
     * Interface identity, attachment generation, names and MACs are fixed for
     * this provider incarnation. Disabled links retain their configured policy.
     */
    static int prepare(const tunix_net_message& request, const Configuration& admitted,
                       unsigned devices, Configuration& output,
                       const uint16_t* effective_mtu = nullptr) {
        if (request.count > page_capacity)
            return E2BIG;
        return prepare(request.records, request.count, admitted, devices, output, effective_mtu);
    }

    static int prepare(const tunix_net_record* records, size_t count, const Configuration& admitted,
                       unsigned devices, Configuration& output,
                       const uint16_t* effective_mtu = nullptr) {
        const uint64_t links_expected = uint64_t(devices) + 1;
        if (count <= links_expected)
            return EINVAL;
        size_t addresses = 0, routes = 0;
        for (size_t i = 0; i < count; ++i) {
            addresses += records[i].kind == TU_NET_ADDRESS && records[i].interface_id > 1;
            routes += records[i].kind == TU_NET_ROUTE;
        }
        Configuration candidate;
        internet::Owner::Routes all;
        if (!candidate.records.reserve(count) || !all.reserve(addresses, routes) ||
            !candidate.routes.reserve(addresses, routes))
            return ENOMEM;
        size_t links = 0;
        bool loopback_address = false;
        for (size_t i = 0; i < count; ++i) {
            const auto& record = records[i];
            if (!record.interface_id || record.interface_id > links_expected)
                return ENODEV;
            const auto* original = admitted.link(record.interface_id);
            if (!original || record.attachment != original->attachment)
                return EAGAIN;
            for (auto byte : record.reserved)
                if (byte)
                    return EINVAL;
            tunix_net_record valid{};
            valid.interface_id = record.interface_id;
            valid.attachment = record.attachment;
            valid.kind = record.kind;
            if (record.kind == TU_NET_LINK) {
                if (candidate.link(record.interface_id))
                    return EEXIST;
                valid = *original;
                valid.received = record.received;
                valid.transmitted = record.transmitted;
                const unsigned allowed =
                    TUNIX_NET_UP | (record.interface_id > 1 ? TUNIX_NET_DHCP : 0);
                valid.flags = (original->flags & TUNIX_NET_LOOPBACK) | (record.flags & allowed);
                if (memcmp(&valid, &record, sizeof(record)))
                    return EINVAL;
                valid.received = valid.transmitted = 0;
                if (record.interface_id == 1)
                    candidate.loopback = record.flags & TUNIX_NET_UP;
                ++links;
            } else if (record.kind == TU_NET_ADDRESS) {
                valid.address = record.address;
                valid.prefix = record.prefix;
                if (memcmp(&valid, &record, sizeof(record)) || record.prefix > 32)
                    return EINVAL;
                if (record.interface_id == 1) {
                    if (record.address != 0x7f000001 || record.prefix != 8 || loopback_address)
                        return EINVAL;
                    loopback_address = true;
                } else if (!all.add_interface(
                               {{1, record.interface_id, record.attachment},
                                record.address,
                                uint8_t(record.prefix),
                                effective_mtu && effective_mtu[record.interface_id - 2]
                                    ? effective_mtu[record.interface_id - 2]
                                    : uint16_t(original->mtu)}))
                    return EINVAL;
            } else if (record.kind == TU_NET_ROUTE) {
                valid.address = record.address;
                valid.gateway = record.gateway;
                valid.prefix = record.prefix;
                valid.metric = record.metric;
                if (record.interface_id == 1 || memcmp(&valid, &record, sizeof(record)) ||
                    record.prefix > 32)
                    return EINVAL;
            } else
                return EINVAL;
            if (!candidate.records.append(valid))
                return ENOMEM;
        }
        if (links != links_expected || !loopback_address)
            return EINVAL;
        for (const auto& record : candidate.records) {
            if (record.kind != TU_NET_ROUTE)
                continue;
            if (!all.add_route({{1, record.interface_id, record.attachment},
                                record.address,
                                record.gateway,
                                record.metric,
                                uint8_t(record.prefix)}))
                return EINVAL;
        }
        for (const auto& record : candidate.records) {
            const auto* link = candidate.link(record.interface_id);
            if (record.kind != TU_NET_ADDRESS || record.interface_id == 1 ||
                !(link->flags & TUNIX_NET_UP))
                continue;
            const internet::InterfaceAddress address{{1, record.interface_id, record.attachment},
                                                     record.address,
                                                     uint8_t(record.prefix),
                                                     effective_mtu &&
                                                             effective_mtu[record.interface_id - 2]
                                                         ? effective_mtu[record.interface_id - 2]
                                                         : uint16_t(link->mtu)};
            if (!candidate.routes.add_interface(address))
                return EINVAL;
        }
        for (const auto& record : candidate.records) {
            if (record.kind == TU_NET_ROUTE &&
                (candidate.link(record.interface_id)->flags & TUNIX_NET_UP))
                if (!candidate.routes.add_route({{1, record.interface_id, record.attachment},
                                                 record.address,
                                                 record.gateway,
                                                 record.metric,
                                                 uint8_t(record.prefix)}))
                    return EINVAL;
        }
        candidate.routes.seal();
        output = static_cast<Configuration&&>(candidate);
        return 0;
    }
};
}

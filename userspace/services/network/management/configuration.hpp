#pragma once
#include "../internet/owner.hpp"
#include <tunix/network_management.h>
#include <errno.h>
#include <string.h>

namespace network::management {
/** Private immutable configuration prepared outside packet workers. The native
 * transport page is independent of the eight-address deployment quota. Only
 * exact admitted attachments are eligible; records never create authority.
 */
struct Configuration {
    tunix_net_record records[64]{};
    unsigned count{};
    internet::Owner::Routes routes;
    internet::InterfaceAddress primary[2]{};
    bool loopback = true;

    const tunix_net_record* link(uint64_t id) const {
        for (unsigned i = 0; i < count; ++i)
            if (records[i].kind == TU_NET_LINK && records[i].interface_id == id)
                return &records[i];
        return nullptr;
    }

    /** Validate an entire replacement, leaving output untouched on failure.
     * Interface identity, attachment generation, names and MACs are fixed for
     * this provider incarnation. Disabled links retain their configured policy.
     */
    static int prepare(const tunix_net_message& request, const Configuration& admitted,
                       unsigned devices, Configuration& output,
                       const uint16_t* effective_mtu = nullptr) {
        if (request.count > 64 || devices > 2)
            return E2BIG;
        Configuration candidate;
        internet::Owner::Routes all;
        unsigned addresses[3]{}, links = 0, route_count = 0;
        for (unsigned i = 0; i < request.count; ++i) {
            const auto& record = request.records[i];
            if (!record.interface_id || record.interface_id > devices + 1)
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
                const unsigned allowed = TUNIX_NET_UP | (record.interface_id > 1 ? TUNIX_NET_DHCP : 0);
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
                if (++addresses[record.interface_id - 1] > internet::ipv4_addresses_per_interface)
                    return ENOSPC;
                if (record.interface_id == 1) {
                    if (record.address != 0x7f000001 || record.prefix != 8 || addresses[0] != 1)
                        return EINVAL;
                } else if (!all.add_interface({{1, record.interface_id, record.attachment},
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
                    record.prefix > 32 || ++route_count > 32)
                    return EINVAL;
            } else
                return EINVAL;
            candidate.records[candidate.count++] = valid;
        }
        if (links != devices + 1 || addresses[0] != 1)
            return EINVAL;
        for (unsigned i = 0; i < candidate.count; ++i) {
            const auto& record = candidate.records[i];
            if (record.kind != TU_NET_ROUTE)
                continue;
            if (!all.add_route({{1, record.interface_id, record.attachment},
                                record.address,
                                record.gateway,
                                record.metric,
                                uint8_t(record.prefix)}))
                return EINVAL;
        }
        for (unsigned i = 0; i < candidate.count; ++i) {
            const auto& record = candidate.records[i];
            const auto* link = candidate.link(record.interface_id);
            if (record.kind != TU_NET_ADDRESS || record.interface_id == 1 ||
                !(link->flags & TUNIX_NET_UP))
                continue;
            const internet::InterfaceAddress address{{1, record.interface_id, record.attachment},
                                                     record.address,
                                                     uint8_t(record.prefix),
                                                     effective_mtu && effective_mtu[record.interface_id - 2]
                                                         ? effective_mtu[record.interface_id - 2]
                                                         : uint16_t(link->mtu)};
            if (!candidate.routes.add_interface(address))
                return EINVAL;
            auto& primary = candidate.primary[record.interface_id - 2];
            if (!primary.address)
                primary = address;
        }
        for (unsigned i = 0; i < candidate.count; ++i) {
            const auto& record = candidate.records[i];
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
        output = candidate;
        return 0;
    }
};
}

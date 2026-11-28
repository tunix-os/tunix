#pragma once
#include "dhcp4_wire.hpp"
#include "../configuration/shared_array.hpp"

namespace network::autoconf::dhcp4 {
enum class LeasePhase { bound, renewing, rebinding, expired };

/** A lease candidate produced by a matched ACK. The owner still needs address
 * conflict detection and configuration admission before publishing it. */
struct Lease {
    uint32_t address{}, server{};
    uint8_t prefix{};
    uint16_t mtu{};
    uint64_t renew_at{}, rebind_at{}, expires_at{}; ///< Absolute monotonic nanoseconds.
    unsigned dns_count{};
    uint32_t dns[dns_limit]{};
    configuration::SharedArray<Route> routes;

    LeasePhase phase(uint64_t now) const {
        if (expires_at == UINT64_MAX)
            return LeasePhase::bound;
        if (now >= expires_at)
            return LeasePhase::expired;
        if (now >= rebind_at)
            return LeasePhase::rebinding;
        if (now >= renew_at)
            return LeasePhase::renewing;
        return LeasePhase::bound;
    }
};

/** Validate an ACK for the expected address. A renewal of an existing address
 * may omit yiaddr. A new lease must carry yiaddr and a contiguous subnet mask.
 * Use the timestamp of the first transmitted REQUEST in this exchange. Failure
 * leaves output untouched, including when the ACK arrives after expiry. */
inline bool make_lease(const Reply& reply, uint32_t expected_address, bool renewal,
                       uint64_t request_sent, uint64_t now, Lease& output) {
    if (reply.message != Message::ack || !physical_unicast(reply.server) ||
        !physical_unicast(expected_address) || !reply.lifetime || !reply.has_mask ||
        (reply.address != expected_address && !(renewal && !reply.address)) ||
        request_sent > now || now == UINT64_MAX || reply.dns_count > dns_limit)
        return false;

    const unsigned prefix = __builtin_popcount(reply.mask);
    if (internet::prefix_mask(prefix) != reply.mask)
        return false;
    const uint32_t host = expected_address & ~reply.mask;
    if (prefix < 31 && (!host || host == ~reply.mask))
        return false;

    Lease lease{};
    lease.address = expected_address;
    lease.server = reply.server;
    lease.prefix = prefix;
    lease.mtu = reply.mtu;
    lease.dns_count = reply.dns_count;
    memcpy(lease.dns, reply.dns, sizeof(lease.dns));
    if (reply.lifetime == UINT32_MAX) {
        lease.renew_at = lease.rebind_at = lease.expires_at = UINT64_MAX;
    } else {
        constexpr uint64_t second = 1000000000;
        const uint64_t duration = reply.lifetime * second;
        if (duration >= UINT64_MAX - request_sent || now - request_sent >= duration)
            return false;
        uint64_t renew = reply.t1 ? reply.t1 * second : duration / 2;
        const uint64_t default_rebind = duration - duration / 8;
        uint64_t rebind = reply.t2 ? reply.t2 * second : default_rebind;
        if (renew >= rebind || rebind >= duration) {
            renew = duration / 2;
            rebind = default_rebind;
        }
        lease.renew_at = request_sent + renew;
        lease.rebind_at = request_sent + rebind;
        lease.expires_at = request_sent + duration;
    }
    configuration::Buffer<Route> routes;
    if (reply.classless) {
        if (!routes.reserve(reply.routes.count))
            return false;
        for (const auto& route : reply.routes)
            if (!routes.append(route))
                return false;
    } else {
        // Preserve the server's router preference order for the publisher.
        if (!routes.reserve(reply.routers.count))
            return false;
        for (const auto gateway : reply.routers)
            if (!routes.append({0, gateway, 0}))
                return false;
    }
    if (!lease.routes.replace(static_cast<configuration::Buffer<Route>&&>(routes)))
        return false;
    output = static_cast<Lease&&>(lease);
    return true;
}
}

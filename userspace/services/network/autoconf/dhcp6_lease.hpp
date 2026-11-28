#pragma once
#include "dhcp6_wire.hpp"

namespace network::autoconf::dhcp6 {
inline constexpr uint64_t second = 1000000000, never = UINT64_MAX;

struct AddressLease {
    Address address;
    uint64_t preferred_until{}, valid_until{};
};

/** One IA_NA publication. DHCPv6 grants address bits and lifetimes. Prefixes,
 * on-link determination and default routers come from separate IPv6 policy. */
struct Lease {
    Duid server;
    uint64_t renew_at = never, rebind_at = never, information_until = never;
    unsigned dns_count{}, search_count{};
    configuration::SharedArray<AddressLease> addresses;
    Address dns[dns_limit]{};
    resolver::Name searches[search_limit];

    uint64_t deadline() const {
        uint64_t next = renew_at < rebind_at ? renew_at : rebind_at;
        if (information_until < next)
            next = information_until;
        for (const auto& address : addresses) {
            if (address.preferred_until < next)
                next = address.preferred_until;
            if (address.valid_until < next)
                next = address.valid_until;
        }
        return next;
    }
};

inline bool deadline(uint64_t now, uint32_t seconds, uint64_t& out) {
    if (seconds == UINT32_MAX) {
        out = never;
        return true;
    }
    const uint64_t duration = seconds * second;
    if (duration >= never - now)
        return false;
    out = now + duration;
    return true;
}

/** Normalize a matched Reply. Relative times start at receipt of this message.
 * valid=0 withdrawals stay in the candidate for the publication merger. Failure
 * leaves the old lease intact. Timers with invalid ordering reject the IA_NA. */
inline bool make_lease(const Reply& reply, bool information_only, uint64_t now, Lease& output) {
    if (reply.message != Message::reply || !reply.server.valid() || reply.status ||
        reply.dns_count > dns_limit ||
        reply.search_count > search_limit || now == never ||
        (!information_only &&
         (!reply.has_ia || reply.ia_status || (reply.t1 && reply.t2 && reply.t1 > reply.t2))))
        return false;
    Lease next;
    next.server = reply.server;
    next.dns_count = reply.dns_count;
    next.search_count = reply.search_count;
    memcpy(next.dns, reply.dns, sizeof(next.dns));
    for (unsigned i = 0; i < reply.search_count; ++i)
        next.searches[i] = reply.searches[i];
    if (information_only) {
        if (!deadline(now, reply.information_refresh, next.information_until))
            return false;
        output = next;
        return true;
    }
    uint32_t shortest = UINT32_MAX;
    configuration::Buffer<AddressLease> addresses;
    if (!addresses.reserve(reply.addresses.size()))
        return false;
    for (const auto& binding : reply.addresses) {
        AddressLease address{binding.address};
        if (!deadline(now, binding.preferred, address.preferred_until) ||
            !deadline(now, binding.valid, address.valid_until) || !addresses.append(address))
            return false;
        const uint32_t basis = binding.preferred ? binding.preferred : binding.valid;
        if (binding.valid && basis < shortest)
            shortest = basis;
    }
    const uint64_t basis = shortest == UINT32_MAX ? never : shortest * second;
    if (reply.t1) {
        if (!deadline(now, reply.t1, next.renew_at))
            return false;
    } else if (basis != never) {
        next.renew_at = now + basis / 2;
    }
    if (reply.t2) {
        if (!deadline(now, reply.t2, next.rebind_at))
            return false;
    } else if (basis != never) {
        next.rebind_at = now + (basis / 5) * 4;
    }
    if (next.renew_at > next.rebind_at) {
        // A supplied timer can be below the independently selected default.
        // Choose earlier renewal without extending the server's rebinding time.
        if (!reply.t1)
            next.renew_at = now + (next.rebind_at - now) / 2;
        else if (!reply.t2)
            next.rebind_at = next.renew_at;
    }
    if (!next.addresses.replace(static_cast<configuration::Buffer<AddressLease>&&>(addresses)))
        return false;
    output = static_cast<Lease&&>(next);
    return true;
}
}

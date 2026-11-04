#pragma once
#include <stddef.h>
#include <stdint.h>

namespace network::internet {
/** Routing identities are labels, never capabilities. A replacement attachment
 * must receive a fresh generation before any snapshot can select it. */
struct Attachment {
    uint64_t domain{}, interface{}, generation{};
    bool operator==(const Attachment&) const = default;

    bool valid() const {
        return domain && interface && generation;
    }
};

inline uint32_t prefix_mask(unsigned length) {
    return length ? (length <= 32 ? ~uint32_t(0) << (32 - length) : 0) : 0;
}

/** Initial unicast policy excludes unspecified, loopback, multicast and reserved
 * addresses from physical interfaces. Loopback is handled by a separate owner. */
inline bool physical_unicast(uint32_t address) {
    const auto first = address >> 24;
    return first && first != 127 && first < 224;
}

/** One configured physical address; the enclosing owner validates attachment authority. */
struct InterfaceAddress {
    Attachment attachment{};
    uint32_t address{};
    uint8_t prefix{}; ///< CIDR length, 0..32.
    uint16_t mtu{};   ///< IPv4 bytes, excluding Ethernet header.
};

/** Explicit route; network must have all host bits cleared. */
struct Route {
    Attachment attachment{};
    uint32_t network{}, gateway{}, metric{};
    uint8_t prefix{};
};

/** Borrowed selection by value; the caller must still pin the selected attachment. */
struct SelectedRoute {
    Attachment attachment{};
    uint32_t source{}, next_hop{};
    uint16_t mtu{};
};

/** Bounded unpublished builder / immutable read snapshot. The owner builds and
 * seals a replacement before publishing it with its own lifetime protection.
 * This object supplies neither concurrency control nor attachment authority.
 * One address per attachment initially; strong-host source selection prevents
 * a physical route from borrowing another interface's source address.
 */
template <size_t Interfaces, size_t Routes> class RouteSnapshot {
    static_assert(Interfaces && Routes);
    InterfaceAddress interfaces_[Interfaces]{};
    Route routes_[Routes]{};
    size_t interface_count_{}, route_count_{};
    bool sealed_{};

    const InterfaceAddress* find(Attachment identity) const {
        for (size_t i = 0; i < interface_count_; ++i)
            if (interfaces_[i].attachment == identity)
                return &interfaces_[i];
        return nullptr;
    }

    static bool on_link(const InterfaceAddress& interface, uint32_t address) {
        const auto mask = prefix_mask(interface.prefix);
        if ((address & mask) != (interface.address & mask))
            return false;
        // /31 point-to-point and /32 host routes have no subnet broadcast.
        return interface.prefix >= 31 || ((address & ~mask) && (address & ~mask) != ~mask);
    }

    static bool precedes(const Route& a, const Route& b) {
        if (a.prefix != b.prefix)
            return a.prefix > b.prefix;
        if (a.metric != b.metric)
            return a.metric < b.metric;
        if (a.attachment.interface != b.attachment.interface)
            return a.attachment.interface < b.attachment.interface;
        if (a.attachment.generation != b.attachment.generation)
            return a.attachment.generation < b.attachment.generation;
        return a.gateway < b.gateway;
    }

public:
    /** Reject duplicates, invalid addresses and unsupported MTUs without mutation.
     * The IPv4 minimum reassembly size is not a minimum interface MTU. */
    bool add_interface(InterfaceAddress value) {
        if (sealed_ || interface_count_ == Interfaces || !value.attachment.valid() ||
            !physical_unicast(value.address) || value.prefix > 32 || value.mtu < 68 ||
            !on_link(value, value.address))
            return false;
        for (size_t i = 0; i < interface_count_; ++i) {
            const auto& old = interfaces_[i];
            if (old.attachment.domain == value.attachment.domain &&
                (old.attachment.interface == value.attachment.interface ||
                 old.address == value.address))
                return false;
        }
        interfaces_[interface_count_++] = value;
        return true;
    }

    /** Routes must name an existing exact generation. A zero gateway means direct
     * delivery and requires a prefix contained within the interface's subnet. */
    bool add_route(Route value) {
        const auto* interface = find(value.attachment);
        if (sealed_ || route_count_ == Routes || !interface || value.prefix > 32 ||
            (value.network & ~prefix_mask(value.prefix)))
            return false;
        if (value.gateway) {
            if (!physical_unicast(value.gateway) || value.gateway == interface->address ||
                !on_link(*interface, value.gateway))
                return false;
        } else if (value.prefix < interface->prefix ||
                   (value.network & prefix_mask(interface->prefix)) !=
                       (interface->address & prefix_mask(interface->prefix)))
            return false;
        for (size_t i = 0; i < route_count_; ++i) {
            const auto& old = routes_[i];
            if (old.attachment == value.attachment && old.network == value.network &&
                old.prefix == value.prefix && old.gateway == value.gateway)
                return false;
        }
        routes_[route_count_++] = value;
        return true;
    }

    void seal() {
        sealed_ = true;
    }

    /** Resolve local/loopback before physical routing. The caller queues work
     * to the selected owner; it must not call another thread's Owner directly.
     * Loopback chooses the lowest interface identity deterministically. */
    bool local(uint64_t domain, uint32_t destination, uint32_t bound_source,
               SelectedRoute& output) const {
        if (!sealed_ || !domain)
            return false;
        const bool loopback = (destination >> 24) == 127;
        const InterfaceAddress* best = nullptr;
        for (size_t i = 0; i < interface_count_; ++i) {
            const auto& candidate = interfaces_[i];
            if (candidate.attachment.domain != domain ||
                (!loopback && candidate.address != destination))
                continue;
            const uint32_t source =
                loopback ? (bound_source ? bound_source : 0x7f000001) : candidate.address;
            if (bound_source && (loopback ? (bound_source >> 24) != 127 : bound_source != source))
                continue;
            if (!best || candidate.attachment.interface < best->attachment.interface)
                best = &candidate;
        }
        if (!best)
            return false;
        output = {best->attachment,
                  loopback ? (bound_source ? bound_source : 0x7f000001) : best->address,
                  destination, best->mtu};
        return true;
    }

    /** Physical egress only. Local/loopback delivery must be resolved by its owner
     * first. Never select across domains; bound_source=0 requests automatic choice.
     * Failure leaves output untouched. No implicit route or default gateway. */
    bool select(uint64_t domain, uint32_t destination, uint32_t bound_source,
                SelectedRoute& output) const {
        if (!sealed_ || !domain || !physical_unicast(destination))
            return false;
        // A less-specific/default route must not turn a local subnet broadcast
        // or subnet identifier into ordinary unicast via another gateway.
        for (size_t i = 0; i < interface_count_; ++i) {
            const auto& interface = interfaces_[i];
            const auto mask = prefix_mask(interface.prefix);
            if (interface.attachment.domain == domain && interface.prefix < 31 &&
                (destination & mask) == (interface.address & mask) &&
                !on_link(interface, destination))
                return false;
        }
        const Route* best = nullptr;
        for (size_t i = 0; i < route_count_; ++i) {
            const auto& candidate = routes_[i];
            if (candidate.attachment.domain != domain ||
                (destination & prefix_mask(candidate.prefix)) != candidate.network)
                continue;
            const auto* interface = find(candidate.attachment);
            if (!interface || (bound_source && bound_source != interface->address))
                continue;
            if (!candidate.gateway && !on_link(*interface, destination))
                continue;
            if (!best || precedes(candidate, *best))
                best = &candidate;
        }
        if (!best)
            return false;
        const auto* interface = find(best->attachment);
        output = {best->attachment, interface->address, best->gateway ? best->gateway : destination,
                  interface->mtu};
        return true;
    }
};
}

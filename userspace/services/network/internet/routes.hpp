#pragma once
#include <stddef.h>
#include <stdint.h>

namespace network::internet {
/** Internal deployment quota, deliberately absent from public wire layouts. */
inline constexpr unsigned ipv4_addresses_per_interface = 8;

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
 * Multiple addresses share one attachment and MTU. Insertion order defines the
 * primary address within a subnet; automatic source selection prefers the most
 * specific on-link prefix. Strong-host selection never borrows another link's
 * source. Interfaces bounds address records, not physical attachment count.
 */
template <size_t Interfaces, size_t Routes> class RouteSnapshot {
    static_assert(Interfaces && Routes);
    InterfaceAddress interfaces_[Interfaces]{};
    Route routes_[Routes]{};
    size_t interface_count_{}, route_count_{};
    bool sealed_{};

    const InterfaceAddress* find(Attachment identity, uint32_t address = 0) const {
        for (size_t i = 0; i < interface_count_; ++i)
            if (interfaces_[i].attachment == identity &&
                (!address || interfaces_[i].address == address))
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
    // Implementation quota; management enumeration must not embed this bound.
    static constexpr unsigned addresses_per_interface = ipv4_addresses_per_interface;

    size_t address_count() const {
        return interface_count_;
    }

    const InterfaceAddress* address_at(size_t index) const {
        return index < interface_count_ ? &interfaces_[index] : nullptr;
    }

    bool owns(Attachment attachment, uint32_t address) const {
        return sealed_ && address && find(attachment, address);
    }

    /** Select an ARP sender/source on this exact link. A bound source need not
     * share the next-hop subnet, but it must belong to the same attachment.
     * Automatic selection prefers the longest matching subnet, then primary.
     */
    const InterfaceAddress* source(Attachment attachment, uint32_t next_hop,
                                   uint32_t bound = 0) const {
        if (!sealed_)
            return nullptr;
        if (bound)
            return find(attachment, bound);
        const InterfaceAddress* first = nullptr;
        const InterfaceAddress* best = nullptr;
        for (size_t i = 0; i < interface_count_; ++i) {
            const auto& address = interfaces_[i];
            if (!(address.attachment == attachment))
                continue;
            if (!first)
                first = &address;
            if (on_link(address, next_hop) && (!best || address.prefix > best->prefix))
                best = &address;
        }
        return best ? best : first;
    }

    bool reachable(Attachment attachment, uint32_t peer) const {
        if (!sealed_ || !physical_unicast(peer))
            return false;
        for (size_t i = 0; i < interface_count_; ++i)
            if (interfaces_[i].attachment == attachment && on_link(interfaces_[i], peer))
                return true;
        return false;
    }

    /** Reject local spoofing and subnet/broadcast sources for every configured
     * subnet, including secondary prefixes. Remote routed sources remain valid. */
    bool valid_peer(Attachment attachment, uint32_t peer) const {
        if (!sealed_ || !physical_unicast(peer) || owns(attachment, peer))
            return false;
        for (size_t i = 0; i < interface_count_; ++i) {
            const auto& address = interfaces_[i];
            if (address.attachment == attachment &&
                (peer & prefix_mask(address.prefix)) ==
                    (address.address & prefix_mask(address.prefix)) &&
                !on_link(address, peer))
                return false;
        }
        return true;
    }

    /** Reject duplicates, invalid addresses and unsupported MTUs without mutation.
     * The IPv4 minimum reassembly size is not a minimum interface MTU. */
    bool add_interface(InterfaceAddress value) {
        if (sealed_ || interface_count_ == Interfaces || !value.attachment.valid() ||
            !physical_unicast(value.address) || value.prefix > 32 || value.mtu < 68 ||
            !on_link(value, value.address))
            return false;
        unsigned attached = 0;
        for (size_t i = 0; i < interface_count_; ++i) {
            const auto& old = interfaces_[i];
            if (old.attachment.domain != value.attachment.domain)
                continue;
            if (old.address == value.address)
                return false;
            if (old.attachment.interface != value.attachment.interface)
                continue;
            if (!(old.attachment == value.attachment) || old.mtu != value.mtu)
                return false;
            ++attached;
        }
        if (attached == addresses_per_interface)
            return false;
        interfaces_[interface_count_++] = value;
        return true;
    }

    /** Routes must name an existing exact generation. A zero gateway means direct
     * delivery and requires a prefix contained within the interface's subnet. */
    bool add_route(Route value) {
        if (sealed_ || route_count_ == Routes || value.prefix > 32 ||
            (value.network & ~prefix_mask(value.prefix)))
            return false;
        bool reachable = false;
        for (size_t i = 0; i < interface_count_; ++i) {
            const auto& address = interfaces_[i];
            if (!(address.attachment == value.attachment))
                continue;
            if (value.gateway) {
                if (value.gateway == address.address)
                    return false;
                // A broader secondary prefix must not turn another configured
                // subnet's identifier/broadcast into a unicast gateway.
                if ((value.gateway & prefix_mask(address.prefix)) ==
                        (address.address & prefix_mask(address.prefix)) &&
                    !on_link(address, value.gateway))
                    return false;
                reachable |= physical_unicast(value.gateway) && on_link(address, value.gateway);
            } else {
                reachable |= value.prefix >= address.prefix &&
                             (value.network & prefix_mask(address.prefix)) ==
                                 (address.address & prefix_mask(address.prefix));
            }
        }
        if (!reachable)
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
    bool local(uint64_t domain, uint32_t destination, uint32_t bound_source, SelectedRoute& output,
               const Attachment* required = nullptr) const {
        if (!sealed_ || !domain)
            return false;
        const bool loopback = (destination >> 24) == 127;
        const InterfaceAddress* best = nullptr;
        for (size_t i = 0; i < interface_count_; ++i) {
            const auto& candidate = interfaces_[i];
            if (candidate.attachment.domain != domain ||
                (required && !(candidate.attachment == *required)) ||
                (!loopback && candidate.address != destination))
                continue;
            if (bound_source && (loopback ? (bound_source >> 24) != 127
                                          : !find(candidate.attachment, bound_source)))
                continue;
            if (!best || candidate.attachment.interface < best->attachment.interface)
                best = &candidate;
        }
        if (!best)
            return false;
        output = {best->attachment,
                  loopback ? (bound_source ? bound_source : 0x7f000001)
                           : (bound_source ? bound_source : best->address),
                  destination, best->mtu};
        return true;
    }

    /** Physical egress only. Local/loopback delivery must be resolved by its owner
     * first. Never select across domains; bound_source=0 requests automatic choice.
     * Failure leaves output untouched. No implicit route or default gateway.
     * required filters an already-admitted attachment before route ranking; it
     * grants no authority. This supports scoped DNS without borrowing a better
     * route or source from another link. */
    bool select(uint64_t domain, uint32_t destination, uint32_t bound_source, SelectedRoute& output,
                const Attachment* required = nullptr) const {
        if (!sealed_ || !domain || !physical_unicast(destination))
            return false;
        // A less-specific/default route must not turn a local subnet broadcast
        // or subnet identifier into ordinary unicast via another gateway.
        for (size_t i = 0; i < interface_count_; ++i) {
            const auto& interface = interfaces_[i];
            const auto mask = prefix_mask(interface.prefix);
            if (interface.attachment.domain == domain &&
                (!required || interface.attachment == *required) && interface.prefix < 31 &&
                (destination & mask) == (interface.address & mask) &&
                !on_link(interface, destination))
                return false;
        }
        const Route* best = nullptr;
        for (size_t i = 0; i < route_count_; ++i) {
            const auto& candidate = routes_[i];
            if (candidate.attachment.domain != domain ||
                (required && !(candidate.attachment == *required)) ||
                (destination & prefix_mask(candidate.prefix)) != candidate.network)
                continue;
            const auto* interface =
                source(candidate.attachment, candidate.gateway ? candidate.gateway : destination,
                       bound_source);
            if (!interface)
                continue;
            if (!candidate.gateway && !reachable(candidate.attachment, destination))
                continue;
            if (!best || precedes(candidate, *best))
                best = &candidate;
        }
        if (!best)
            return false;
        const auto* interface =
            source(best->attachment, best->gateway ? best->gateway : destination, bound_source);
        output = {best->attachment, interface->address, best->gateway ? best->gateway : destination,
                  interface->mtu};
        return true;
    }
};
}

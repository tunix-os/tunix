// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "ipv6/address.hpp"
#include "../../../include/tunix/network_socket.hpp"

namespace network {
/** Address identity for scoped IPv6 sockets. Global addresses have scope zero;
 * link-local bits are keyed by the admitted interface, never a CPU or queue. */
struct Scoped6 {
    ipv6::Address address;
    uint32_t scope{};

    explicit operator bool() const {
        return !address.unspecified();
    }

    bool operator==(const Scoped6&) const = default;
};

/** Family codecs keep wire representations out of the shared TCP state machine.
 * They cannot grant scope authority: route selection validates the interface. */
struct IPv4Family {
    using Address = uint32_t;
    using Wire = socket::Address;
    using Datagram = socket::Datagram;
    static constexpr unsigned tcp_kind = 1, udp_kind = 2, ip_header = 20, default_mss = 536;

    static Address decode(const Wire& wire) {
        return internet::read32(wire.address);
    }

    static bool valid(const Wire& wire) {
        return !wire.reserved[0] && !wire.reserved[1];
    }

    static Wire encode(Address address, uint16_t port) {
        Wire wire{};
        internet::write32(wire.address, address);
        internet::write16(wire.port, port);
        return wire;
    }

    static uint64_t hash(Address local, Address peer) {
        return uint64_t(local) << 32 | peer;
    }

    static bool overlap(Address a, Address b) {
        return !a || !b || a == b;
    }
};

struct IPv6Family {
    using Address = Scoped6;
    using Wire = socket::Address6;
    using Datagram = socket::Datagram6;
    static constexpr unsigned tcp_kind = 5, udp_kind = 6, ip_header = 40, default_mss = 1220;

    static Address decode(const Wire& wire) {
        Address value;
        memcpy(value.address.bytes, wire.address, 16);
        value.scope = wire.scope;
        return value;
    }

    static bool valid(const Wire& wire) {
        const auto value = decode(wire);
        // IPv4-mapped sockets have an explicit future dual-stack policy; never
        // silently reinterpret their address as native IPv4 under another realm.
        return !wire.reserved[0] && !wire.reserved[1] && !value.address.mapped() &&
               (value.address.link_local() ? value.scope != 0 : value.scope == 0);
    }

    static Wire encode(Address address, uint16_t port) {
        Wire wire{};
        memcpy(wire.address, address.address.bytes, 16);
        internet::write16(wire.port, port);
        wire.scope = address.scope;
        return wire;
    }

    static uint64_t hash(Address local, Address peer) {
        uint64_t hash = uint64_t(local.scope) << 32 | peer.scope;
        for (unsigned i = 0; i < 16; i += 4) {
            hash ^= uint64_t(internet::read32(local.address.bytes + i)) << 32 |
                    internet::read32(peer.address.bytes + i);
            hash = (hash ^ (hash >> 29)) * 0x9e3779b97f4a7c15ull;
        }
        return hash;
    }

    static bool overlap(Address a, Address b) {
        return !a || !b || a == b;
    }
};
}

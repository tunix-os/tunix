// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../internet/wire.hpp"

namespace network::ipv6 {
/** Network-order IPv6 bits. Interface scope is carried by the owning endpoint or
 * attachment, so equal link-local bits on different links remain distinct keys. */
struct Address {
    uint8_t bytes[16]{};

    bool operator==(const Address&) const = default;

    bool unspecified() const {
        uint8_t any = 0;
        for (auto b : bytes)
            any |= b;
        return !any;
    }

    bool loopback() const {
        const Address loop{{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};
        return *this == loop;
    }

    bool multicast() const {
        return bytes[0] == 0xff;
    }

    unsigned multicast_scope() const {
        return multicast() ? bytes[1] & 15 : 0;
    }

    bool link_local() const {
        return bytes[0] == 0xfe && (bytes[1] & 0xc0) == 0x80;
    }

    bool mapped() const {
        for (unsigned i = 0; i < 10; ++i)
            if (bytes[i])
                return false;
        return bytes[10] == 0xff && bytes[11] == 0xff;
    }

    bool unicast() const {
        return !unspecified() && !multicast() && !mapped();
    }

    /** Prefix comparisons operate on wire octets, including non-byte prefixes. */
    bool matches(const Address& network, unsigned prefix) const {
        if (prefix > 128)
            return false;
        const unsigned whole = prefix / 8, tail = prefix % 8;
        if (memcmp(bytes, network.bytes, whole))
            return false;
        return !tail || !((bytes[whole] ^ network.bytes[whole]) & (0xff << (8 - tail)));
    }

    Address network(unsigned prefix) const {
        Address result;
        if (prefix > 128)
            return result;
        const auto whole = prefix / 8, tail = prefix % 8;
        memcpy(result.bytes, bytes, whole);
        if (tail)
            result.bytes[whole] = bytes[whole] & (0xff << (8 - tail));
        return result;
    }

    unsigned common_prefix(const Address& other) const {
        unsigned count = 0;
        for (unsigned i = 0; i < 16; ++i) {
            const auto difference = unsigned(bytes[i] ^ other.bytes[i]);
            if (difference)
                return count + __builtin_clz(difference) - 24;
            count += 8;
        }
        return count;
    }

    Address solicited_node() const {
        Address result{{0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0xff}};
        memcpy(result.bytes + 13, bytes + 13, 3);
        return result;
    }

    internet::Mac ethernet_multicast() const {
        internet::Mac result{{0x33, 0x33}};
        memcpy(result.bytes + 2, bytes + 12, 4);
        return result;
    }
};

inline constexpr Address all_nodes{{0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};
inline constexpr Address all_routers{{0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2}};
inline constexpr Address dhcp_servers{{0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 2}};
inline constexpr Address loopback{{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};

/** An initial EUI-64 link-local identity. DAD still gates admission. */
inline Address link_local(internet::Mac mac) {
    Address result{{0xfe, 0x80}};
    result.bytes[8] = mac.bytes[0] ^ 2;
    result.bytes[9] = mac.bytes[1];
    result.bytes[10] = mac.bytes[2];
    result.bytes[11] = 0xff;
    result.bytes[12] = 0xfe;
    memcpy(result.bytes + 13, mac.bytes + 3, 3);
    return result;
}
}

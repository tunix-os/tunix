// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../ip_address.hpp"

namespace network::tcp {
/** Host-order flow identity. Routing resolves interfaces; packets grant no authority. */
template <class Family = IPv4Family> struct BasicTuple {
    typename Family::Address local{}, peer{};
    uint16_t local_port{}, peer_port{};

    bool operator==(const BasicTuple& other) const {
        return local == other.local && peer == other.peer && local_port == other.local_port &&
               peer_port == other.peer_port;
    }
};

using Tuple = BasicTuple<>;
using Tuple6 = BasicTuple<IPv6Family>;
}

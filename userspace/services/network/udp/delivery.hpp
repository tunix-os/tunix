// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "wire.hpp"
#include "../ipv6/wire.hpp"
#include "bindings.hpp"
#include "../owner_queue.hpp"

namespace network::udp {
/** Move-only cross-owner message: immutable packet pin plus copied addressing.
 * The socket owner revalidates endpoint identity and current connected-peer state
 * before enqueueing. A stale bind lookup never holds a dangling endpoint pointer.
 */
template <class Pool, class Family = IPv4Family> struct Delivery {
    uint64_t endpoint{}, domain{};
    typename Family::Address source{}, destination{};
    uint32_t owner{};
    uint16_t source_port{}, destination_port{};
    typename Pool::Pin payload;
};

enum class Input { delivered, malformed, no_port, congested };

/** Called only by the allocating packet owner. choose(owner) returns that
 * producer's exclusive SPSC lane to the destination worker, never a shared MPSC
 * use of OwnerQueue. Failed enqueue releases its pin outside bind-table locks.
 */
template <class Pool, class Table, class Choose>
Input route(const internet::IPv4& ip, uint64_t domain, Pool& pool, Table& table, Choose choose) {
    Datagram datagram;
    if (!decode(ip, datagram))
        return Input::malformed;
    Binding binding;
    if (!table.lookup(domain, ip.destination, datagram.destination, ip.source, datagram.source,
                      binding))
        return Input::no_port;
    auto pin = pool.create(datagram.payload.data, unsigned(datagram.payload.size));
    if (!pin)
        return Input::congested;
    Delivery<Pool> message;
    message.endpoint = binding.endpoint;
    message.domain = domain;
    message.owner = binding.owner;
    message.source = ip.source;
    message.destination = ip.destination;
    message.source_port = datagram.source;
    message.destination_port = datagram.destination;
    message.payload = static_cast<typename Pool::Pin&&>(pin);
    auto* lane = choose(binding.owner);
    return lane && lane->push(message) ? Input::delivered : Input::congested;
}

/** IPv6 routing retains link-local attachment scope in each value identity. */
template <class Pool, class Table, class Choose>
Input route(const ipv6::Packet& ip, uint32_t interface, uint64_t domain, Pool& pool, Table& table,
            Choose choose) {
    ipv6::Datagram datagram;
    if (!ipv6::decode_udp(ip, datagram))
        return Input::malformed;
    const Scoped6 source{ip.source, ip.source.link_local() ? interface : 0};
    const Scoped6 destination{ip.destination, ip.destination.link_local() ? interface : 0};
    Binding6 binding;
    if (!table.lookup(domain, destination, datagram.destination, source, datagram.source, binding))
        return Input::no_port;
    auto pin = pool.create(datagram.payload.data, unsigned(datagram.payload.size));
    if (!pin)
        return Input::congested;
    Delivery<Pool, IPv6Family> message{binding.endpoint,
                                       domain,
                                       source,
                                       destination,
                                       binding.owner,
                                       datagram.source,
                                       datagram.destination,
                                       static_cast<typename Pool::Pin&&>(pin)};
    auto* lane = choose(binding.owner);
    return lane && lane->push(message) ? Input::delivered : Input::congested;
}

/** Called on the socket owner after cross-owner routing. Connect/disconnect or
 * bind withdrawal between lookup and delivery cannot bypass current filters. */
template <class Pool, class Family>
bool matches(const Delivery<Pool, Family>& message, const BasicBinding<Family>& current) {
    return current.endpoint && message.endpoint == current.endpoint &&
           message.domain == current.domain && message.destination_port == current.port &&
           (!current.address || message.destination == current.address) &&
           (!current.peer_port ||
            (message.source == current.peer_address && message.source_port == current.peer_port));
}
}

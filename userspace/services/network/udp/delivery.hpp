#pragma once
#include "wire.hpp"
#include "bindings.hpp"
#include "../owner_queue.hpp"

namespace network::udp {
/** Move-only cross-owner message: immutable packet pin plus copied addressing.
 * The socket owner revalidates endpoint identity and current connected-peer state
 * before enqueueing. A stale bind lookup never holds a dangling endpoint pointer.
 */
template <class Pool> struct Delivery {
    uint64_t endpoint{}, domain{};
    uint32_t source{}, destination{}, owner{};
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

/** Called on the socket owner after cross-owner routing. Connect/disconnect or
 * bind withdrawal between lookup and delivery cannot bypass current filters. */
template <class Pool> bool matches(const Delivery<Pool>& message, const Binding& current) {
    return current.endpoint && message.endpoint == current.endpoint &&
           message.domain == current.domain && message.destination_port == current.port &&
           (!current.address || message.destination == current.address) &&
           (!current.peer_port ||
            (message.source == current.peer_address && message.source_port == current.peer_port));
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "endpoint.hpp"
#include "../socket_ids.hpp"
#include "../socket_table.hpp"
#include "../packet_send_budget.hpp"
#include "delivery.hpp"
#include <tunix/network_socket.hpp>
#include <poll.h>
#include <new>

namespace network::udp {
using Tokens = socket::Tokens;

/** Socket state belongs to one worker for its entire lifetime. The dispatcher
 * routes by the service's nonrecycled endpoint; neither a client nor a wire packet
 * can select a pointer. Bindings are shared metadata; queues and offer ledgers
 * remain owner-local. Transport supplies immutable route selection and bounded
 * all-or-nothing output admission, never a synchronous wait on another owner. */
template <class Pool, class Transport, class Family = IPv4Family> class Server {
    using Address = typename Family::Address;
    using Wire = typename Family::Wire;
    static constexpr size_t maximum_data =
        Family::udp_kind == 6 ? socket::ipv6_udp_payload : socket::ipv4_udp_payload;
    using Binding = BasicBinding<Family>;
    using Table = Bindings<16, 64, Family>;

    struct Socket {
        Binding binding{};
        Endpoint<Pool, Address> queue;
        runtime::PacketSendBudget send_buffer;
        uint64_t cookie{}, sequence{}, offer{}, request{}, last_offer{}, last_request{};
        socket::Operation offered{}, last_finish{};
        uint64_t error_generation{}, offered_error_generation{};
        unsigned last_ready{}, error{}, receive_buffer = default_receive_buffer;
        bool published{}, internal{}; // Trusted owner-local endpoint realm.
        bool withdrawn{};
        Socket *next{}, *previous{}, *hash_next{};
    };

    socket::SocketTable<Socket> sockets_;

    Table& bindings_;
    Transport& transport_;
    unsigned owner_;
    Tokens& tokens_;

    static bool fields(const socket::Request& r, bool internal) {
        using Op = socket::Operation;
        switch (r.operation) {
        case Op::create:
            return r.argument[0] == Family::udp_kind && !r.argument[1] &&
                   r.payload_bytes == (internal ? 0 : sizeof(socket::DatagramBuffers));
        case Op::bind:
            return !r.argument[0] && !r.argument[1] && r.payload_bytes == sizeof(Wire);
        case Op::connect:
            return r.argument[0] <= 1 && !r.argument[1] && r.payload_bytes == sizeof(Wire);
        case Op::send:
            return !(r.argument[0] &
                     ~(uint64_t(3) | (internal ? socket::internal_atomic_datagram : 0))) &&
                   r.argument[1] <= 1 && (!r.argument[1] || r.payload_bytes >= sizeof(Wire));
        case Op::receive:
            return r.argument[0] <= maximum_data && !(r.argument[1] & ~uint64_t(7)) &&
                   !r.payload_bytes;
        case Op::shutdown:
            return r.argument[0] <= 2 && !r.argument[1] && !r.payload_bytes;
        case Op::local_name:
        case Op::peer_name:
        case Op::release:
            return !r.argument[0] && !r.argument[1] && !r.payload_bytes;
        case Op::get_option:
            return !r.argument[1] && !r.payload_bytes;
        case Op::set_option:
            return !r.argument[1];
        case Op::acknowledge:
        case Op::cancel:
            return r.argument[0] && r.argument[1] && !r.payload_bytes;
        default:
            return true; // Unsupported operation is rejected by dispatch below.
        }
    }

    Socket* find(uint64_t id) {
        return sockets_.find(id);
    }

    void destroy(Socket& s) {
        if (s.binding.port && !s.withdrawn)
            bindings_.release(s.binding);
        // Reconstruct owner-confined state only after withdrawing lookup and
        // releasing all queued pins. Other owners retain values, never pointers.
        sockets_.remove(s);
    }

    bool offer(Socket& s, socket::Message& m, socket::Operation operation, uint64_t token = 0) {
        if (s.offer)
            return false;
        if (!token)
            token = tokens_.take();
        if (!token)
            return false;
        s.offer = token;
        s.request = m.request.request;
        s.offered = operation;
        m.reply.outcome = socket::Outcome::offered;
        m.reply.token = s.offer;
        return true;
    }

    int bind(Socket& s, Address address, uint16_t port, bool privileged) {
        if (s.binding.port)
            return EINVAL;
        if (address && !transport_.local(address))
            return EADDRNOTAVAIL;
        auto value = s.binding;
        value.address = address;
        value.port = port;
        const auto error = bindings_.bind(value, privileged);
        if (!error)
            s.binding = value;
        return error;
    }

    static Wire address(Address ip, uint16_t port) {
        return Family::encode(ip, port);
    }

    // A connected local peer never needs a physical IPv4 fragment ID.
    // The resolver's private IPv4 endpoints always send atomic datagrams.
    // For ordinary unconnected sockets the peer is unknown until sendto.
    bool needs_id(const Socket& s) {
        return Family::udp_kind == IPv4Family::udp_kind && !s.internal &&
               (!s.binding.peer_port || !transport_.local(s.binding.peer_address));
    }

    void state(Socket& s, socket::Message& m) {
        // Every publication is ordered, including replies racing an independent
        // readiness update. Kernel ignores older sequence values.
        if (s.sequence == UINT64_MAX) {
            transport_.fatal();
            return;
        }
        m.state_sequence = ++s.sequence;
        m.state_endpoint = s.binding.endpoint;
        const bool writable =
            s.queue.writable() && s.send_buffer.writable() && transport_.writable(needs_id(s));
        m.readiness = (!s.offer && s.queue.readable() ? POLLIN : 0) | (writable ? POLLOUT : 0) |
                      (s.error ? POLLERR : 0);
        if (s.withdrawn)
            m.readiness = POLLERR | POLLHUP;
        s.last_ready = m.readiness;
    }

public:
    Server(unsigned owner, Table& bindings, Transport& transport, Tokens& tokens)
        : bindings_(bindings), transport_(transport), owner_(owner), tokens_(tokens) {}

    bool contains(uint64_t endpoint) {
        return find(endpoint) != nullptr;
    }

    ~Server() {
        clear();
    }

    void clear() {
        while (auto* socket = sockets_.first())
            destroy(*socket);
    }

    /** Caller owns Message exclusively until reply publication. It contains a
     * copied kernel request or a trusted owner-local operation, never a shared
     * client-controlled envelope. internal comes only from in-process adapters.
     * Separate cookie realms prevent kernel FD cookies colliding with local jobs.
     */
    void request(socket::Message& m, bool internal = false, internet::Bytes bulk_send = {},
                 const uint8_t** bulk_receive = nullptr) {
        using Op = socket::Operation;
        using Outcome = socket::Outcome;
        const auto r = m.request;
        m.reply = {socket::version,
                   r.operation,
                   Outcome::completed,
                   r.request,
                   r.endpoint,
                   r.incarnation,
                   r.cookie,
                   0,
                   0,
                   0,
                   0};
        m.readiness = m.state_endpoint = m.state_sequence = 0;
        auto* s = find(r.endpoint);
        if (r.operation == Op::create)
            for (auto& existing : sockets_)
                if (existing.cookie == r.cookie && existing.internal == internal)
                    s = &existing;
        int error = 0;
        bool lease_busy = false;
        const bool large = r.payload_bytes > socket::maximum_payload;
        if (r.abi_version != socket::version || r.reserved || r.flags || !r.request || !r.cookie ||
            (large &&
             (r.operation != Op::send || !bulk_send.data || r.payload_bytes != bulk_send.size)) ||
            !fields(r, internal)) {
            error = EINVAL;
        } else if (r.operation == Op::create) {
            socket::DatagramBuffers buffers{};
            if (!internal)
                memcpy(&buffers, m.data, sizeof(buffers));
            if (s || r.endpoint ||
                (!internal && (!buffers.receive || buffers.receive > INT32_MAX || !buffers.send ||
                               buffers.send > INT32_MAX)))
                error = EINVAL;
            else {
                const auto id = tokens_.endpoint(owner_);
                s = sockets_.create(id);
                if (!s)
                    error = id ? ENOBUFS : EOVERFLOW;
                else {
                    s->cookie = r.cookie;
                    s->internal = internal;
                    s->binding = {1, id, owner_};
                    if (!internal) {
                        s->receive_buffer = buffers.receive;
                        s->queue.resize(buffers.receive);
                        s->send_buffer.limit(buffers.send);
                    }
                    if (!offer(*s, m, Op::create)) {
                        destroy(*s);
                        s = nullptr;
                        error = EOVERFLOW;
                    } else
                        m.reply.result = s->binding.endpoint;
                }
            }
        } else if (!s || r.cookie != s->cookie || s->internal != internal) {
            error = EBADF;
        } else if (r.operation == Op::release) {
            destroy(*s);
            s = nullptr;
        } else if (r.operation == Op::acknowledge || r.operation == Op::cancel) {
            const bool commit = r.operation == Op::acknowledge;
            if (r.argument[0] == s->last_request && r.argument[1] == s->last_offer &&
                r.operation == s->last_finish) {
                // Same terminal decision may be retried. Its opposite may not.
            } else if (!s->offer || r.argument[0] != s->request || r.argument[1] != s->offer) {
                error = EINVAL;
            } else {
                s->last_request = s->request;
                s->last_offer = s->offer;
                s->last_finish = r.operation;
                if (s->offered == Op::create) {
                    if (commit)
                        s->published = true;
                    else {
                        destroy(*s);
                        s = nullptr;
                    }
                } else if (s->offered == Op::receive) {
                    if (!s->queue.finish(s->offer, commit))
                        transport_.fatal();
                } else if (s->offered == Op::get_option && commit &&
                           s->offered_error_generation == s->error_generation)
                    s->error = 0;
                if (s)
                    s->offer = s->request = 0;
            }
        } else if (!s->published) {
            error = EBUSY;
        } else if (s->withdrawn && r.operation != Op::get_option && r.operation != Op::local_name &&
                   r.operation != Op::peer_name)
            error = EADDRNOTAVAIL;
        else if (s->offer && !(s->offered == Op::receive && r.operation == Op::send)) {
            lease_busy = true;
            error = r.operation == Op::receive || r.operation == Op::send ? EAGAIN : EBUSY;
        } else if (r.operation == Op::bind || r.operation == Op::connect) {
            Wire a{};
            if (r.payload_bytes != sizeof(a))
                error = EINVAL;
            else {
                memcpy(&a, m.data, sizeof(a));
                const auto ip = Family::decode(a);
                const auto port = internet::read16(a.port);
                if (!Family::valid(a))
                    error = EINVAL;
                else if (r.operation == Op::bind)
                    error = bind(*s, ip, port, m.uid == 0);
                else if ((ip && !port) || (!ip && port))
                    error = EINVAL;
                else {
                    Address source{};
                    unsigned route = 0;
                    if (ip && !transport_.select(ip, s->binding.address, source, route))
                        error = ENETUNREACH;
                    if (!error && !s->binding.port)
                        error = bind(*s, Address{}, 0, true);
                    if (!error) {
                        if (!bindings_.connect(s->binding, ip, port))
                            transport_.fatal();
                        s->binding.peer_address = ip;
                        s->binding.peer_port = port;
                    }
                }
            }
        } else if (r.operation == Op::local_name || r.operation == Op::peer_name) {
            if (r.operation == Op::peer_name && !s->binding.peer_port)
                error = ENOTCONN;
            else {
                Address source = s->binding.address;
                unsigned route = 0;
                if (!source && s->binding.peer_port)
                    transport_.select(s->binding.peer_address, Address{}, source, route);
                const auto a = r.operation == Op::local_name
                                   ? address(source, s->binding.port)
                                   : address(s->binding.peer_address, s->binding.peer_port);
                memcpy(m.data, &a, sizeof(a));
                m.reply.payload_bytes = sizeof(a);
            }
        } else if (r.operation == Op::send) {
            const auto* input = large ? bulk_send.data : m.data;
            Address destination = s->binding.peer_address;
            uint16_t port = s->binding.peer_port;
            unsigned prefix = 0;
            if (r.argument[1]) {
                if (r.argument[1] != 1 || r.payload_bytes < sizeof(Wire))
                    error = EINVAL;
                else {
                    Wire a;
                    memcpy(&a, input, sizeof(a));
                    if (!Family::valid(a))
                        error = EINVAL;
                    destination = Family::decode(a);
                    port = internet::read16(a.port);
                    prefix = sizeof(a);
                }
            }
            if (!s->queue.writable())
                error = EPIPE;
            if (!error && (!destination || !port))
                error = EDESTADDRREQ;
            if (!error && !s->binding.port)
                error = bind(*s, Address{}, 0, true);
            Address source{};
            unsigned route = 0;
            if (!error && !transport_.select(destination, s->binding.address, source, route))
                error = ENETUNREACH;
            if (!error && r.payload_bytes - prefix > maximum_data)
                error = EMSGSIZE;
            if (!error && s->error) {
                error = s->error;
                s->error = 0;
            }
            if (!error) {
                const internet::Bytes payload{input + prefix, r.payload_bytes - prefix};
                if (internal && (r.argument[0] & socket::internal_atomic_datagram)) {
                    if constexpr (requires {
                                      transport_.send_atomic(route, source, destination,
                                                             s->binding.port, port, payload);
                                  })
                        error = transport_.send_atomic(route, source, destination, s->binding.port,
                                                       port, payload);
                    else
                        error = ENOTSUP;
                } else if constexpr (requires {
                                         transport_.send(route, source, destination,
                                                         s->binding.port, port, payload,
                                                         &s->send_buffer);
                                     })
                    error = transport_.send(route, source, destination, s->binding.port, port,
                                            payload, &s->send_buffer);
                else
                    error =
                        transport_.send(route, source, destination, s->binding.port, port, payload);
                if (!error)
                    m.reply.result = r.payload_bytes - prefix;
            }
        } else if (r.operation == Op::receive) {
            BasicOffer<Address> view;
            if (s->error) {
                error = s->error;
                s->error = 0;
            } else if ((!bulk_receive && r.argument[0] > socket::maximum_payload -
                                                             sizeof(typename Family::Datagram)) ||
                       r.argument[0] > maximum_data || (r.argument[1] & ~uint64_t(7)))
                error = EINVAL;
            else {
                const auto token = tokens_.take();
                error = token ? s->queue.offer(token, r.argument[0], r.argument[1] & 2,
                                               r.argument[1] & 4, view)
                              : EOVERFLOW;
                if (!error && view.token) {
                    typename Family::Datagram data{address(view.address, view.port),
                                                   uint32_t(view.original),
                                                   unsigned(view.truncated)};
                    const auto bytes = sizeof(data) + view.bytes.size;
                    if (!offer(*s, m, Op::receive, token))
                        transport_.fatal();
                    memcpy(m.data, &data, sizeof(data));
                    // The offer owns the immutable pin through ACK/cancel.
                    // Large replies borrow that pin during the broker syscall.
                    if (bytes > socket::maximum_payload)
                        *bulk_receive = view.bytes.data;
                    else if (view.bytes.size)
                        memcpy(m.data + sizeof(data), view.bytes.data, view.bytes.size);
                    m.reply.payload_bytes = bytes;
                    m.reply.result = view.result;
                }
            }
        } else if (r.operation == Op::shutdown) {
            if (r.argument[0] > 2)
                error = EINVAL;
            else
                s->queue.shutdown(unsigned(r.argument[0]));
        } else if (r.operation == Op::get_option || r.operation == Op::set_option) {
            const auto option = r.argument[0];
            if (option != 1 && option != 2 && option != 3 && option != 6)
                error = ENOPROTOOPT;
            else if (r.operation == Op::set_option) {
                uint64_t value = 0;
                const unsigned size = option == 6 ? 4 : 8;
                if (option == 1 || r.payload_bytes != size)
                    error = EINVAL;
                else {
                    memcpy(&value, m.data, size);
                    if (option == 6) {
                        if (s->binding.port)
                            error = EINVAL;
                        else
                            s->binding.reuse = value != 0;
                    } else if (!value || value > INT32_MAX)
                        error = EINVAL;
                    else if (option == 2) {
                        error = s->queue.resize(value);
                        if (!error)
                            s->receive_buffer = value;
                    } else
                        s->send_buffer.limit(value);
                }
            } else {
                const uint64_t value = option == 1   ? s->error
                                       : option == 2 ? s->receive_buffer
                                       : option == 3 ? s->send_buffer.limit()
                                                     : s->binding.reuse;
                m.reply.payload_bytes = option == 1 || option == 6 ? 4 : 8;
                memcpy(m.data, &value, m.reply.payload_bytes);
                if (option == 1) {
                    if (!offer(*s, m, Op::get_option))
                        error = EOVERFLOW;
                    s->offered_error_generation = s->error_generation;
                }
            }
        } else
            error = ENOTSUP;
        if (error) {
            // An error can still have consumed pending SO_ERROR or selected an
            // implicit local port. Do not advertise generic no-effect fallback.
            // SEND EAGAIN specifically guarantees that no datagram was queued.
            m.reply.outcome = lease_busy ? Outcome::rejected_no_effect : Outcome::completed;
            m.reply.error = error;
            m.reply.token = m.reply.result = m.reply.payload_bytes = 0;
        }
        if (s)
            state(*s, m);
    }

    /** Administrative preflight while this owner is paused. Keep existing
     * explicitly bound endpoints valid; callers close them before deleting the
     * address or disabling its link. Wildcard bindings do not pin an address. */
    /** Owner paused at a callback boundary: concrete local bindings pin addresses. */
    template <class Local> bool configuration_allowed(Local local) const {
        for (const auto& socket : sockets_)
            if (!socket.withdrawn && socket.binding.address && !local(socket.binding.address))
                return false;
        return true;
    }

    /** Lease withdrawal retires exact bindings but retains descriptor state
     * and in-flight copyout offers until their ordinary retirement. */
    template <class Local, class Publish> void withdraw(Local local, Publish publish) {
        for (auto& s : sockets_) {
            if (s.withdrawn || !s.binding.address || local(s.binding.address))
                continue;
            bindings_.release(s.binding);
            s.withdrawn = true;
            s.error = EADDRNOTAVAIL;
            if (++s.error_generation == 0)
                transport_.fatal();
            if (s.published) {
                socket::Message m;
                state(s, m);
                publish(m);
            }
        }
    }

    /** Producer-capacity changes may restore POLLOUT without a socket command. */
    template <class Publish> void refresh(Publish publish) {
        const bool atomic_room = transport_.writable(false);
        const bool fragment_room =
            Family::udp_kind == IPv4Family::udp_kind ? transport_.writable(true) : atomic_room;
        for (auto& s : sockets_) {
            if (!s.published || s.withdrawn)
                continue;
            // Only classify peers during a scan when the lanes disagree.
            const bool writable =
                atomic_room != fragment_room && needs_id(s) ? fragment_room : atomic_room;
            const bool was_writable = s.last_ready & POLLOUT;
            // Only this owner can charge a send, and it publishes that state
            // with its reply. Remote retirement can only return credit.
            const bool now_writable =
                writable && s.queue.writable() && (was_writable || s.send_buffer.writable());
            if (was_writable != now_writable) {
                socket::Message m;
                state(s, m);
                publish(m);
            }
        }
    }

    /** Cross-owner lookup is advisory; reconnect/close may have invalidated it. */
    void input(Delivery<Pool, Family>& message, socket::Message& state_message) {
        auto* s = find(message.endpoint);
        if (s && s->published && !s->withdrawn && matches(message, s->binding) &&
            s->queue.receive(message.payload, message.source, message.source_port))
            state(*s, state_message);
    }

    void error(uint64_t endpoint, unsigned value, socket::Message& state_message, Address peer = {},
               uint16_t port = 0) {
        auto* s = find(endpoint);
        if (!s || !s->published || s->withdrawn ||
            (peer && s->binding.peer_port &&
             (peer != s->binding.peer_address || port != s->binding.peer_port)))
            return;
        s->error = value;
        if (++s->error_generation == 0)
            transport_.fatal();
        state(*s, state_message);
    }
};
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "connection.hpp"
#include "directory.hpp"
#include "syncache.hpp"
#include "read_window.hpp"
#include "../socket_ids.hpp"
#include "../socket_table.hpp"
#include <tunix/network_socket.hpp>
#include <poll.h>
#include <new>

namespace network::tcp {
/** Owner-confined stream socket broker. Transport supplies bounded copying emit,
 * local/select, random ISS and fatal(). A receive/accept offer reserves state
 * until the kernel confirms checked copyout and FD publication. All connection
 * buffers are embedded by default; pooled receivers borrow prefunded chunks.
 * SYNs retain small cache entries and reserve credit before advertising it. */
template <class Transport, class Receiver = ReceiveBuffer<65536>, class Family = IPv4Family>
class Server {
    using Address = typename Family::Address;
    using Wire = typename Family::Wire;
    static constexpr size_t maximum_data =
        socket::maximum_payload - sizeof(typename Family::Datagram) < 8164
            ? socket::maximum_payload - sizeof(typename Family::Datagram)
            : 8164;
    using Tuple = BasicTuple<Family>;
    using Binding = BasicBinding<Family>;
    using Listener = BasicListener<Family>;
    using Dir = Directory<16, Family>;
    using Conn = Connection<Transport, Receiver, Address, Family::ip_header>;

    struct Socket {
        Binding binding;
        uint64_t cookie{}, parent{}, sequence{}, offer{}, request{}, last_offer{}, last_request{};
        typename Listener::Ref listener;
        typename Listener::Ticket admission;
        typename Listener::Offer accepted;
        uint64_t accept_cookie{};
        unsigned count{}, backlog{}, last_ready{}, offered_error{}, receive_override{};
        socket::Operation offered{}, last_finish{};
        bool published{}, connection{}, orphan{}, peek{}, keepalive{}, nodelay{}, internal{};
        bool withdrawn{};
        ReadWindow window;
        alignas(Conn) uint8_t storage[sizeof(Conn)];

        Conn& tcp() {
            return *reinterpret_cast<Conn*>(storage);
        }

        Socket *next{}, *previous{}, *hash_next{};
    };

    socket::SocketTable<Socket> sockets_;

    Dir& directory_;
    Transport& transport_;
    socket::Tokens& tokens_;
    unsigned owner_;
    // Single owner writes. Dispatcher samples this only when placing a new endpoint.
    uint64_t placement_load_{};
    uint64_t now_{}, ack_delay_ns_{};
    bool coalesce_windows_{};
    unsigned receive_window_ = 32768; // Standalone default; Runtime installs deployment policy.
    unsigned receive_ceiling_ = 65535;
    bool receive_autotune_{};
    ReceivePool* receive_pool_{};
    SynCache<typename Listener::Ticket, Family> cache_;
    uint64_t reset_epoch_{};
    unsigned resets_{};
    bool clearing_{};
    uint64_t expanded_{}, remote_listener_{}, stale_hints_{};

    static bool fields(const socket::Request& r) {
        using Op = socket::Operation;
        switch (r.operation) {
        case Op::create:
            return r.argument[0] == Family::tcp_kind && !r.argument[1] && !r.payload_bytes;
        case Op::bind:
            return !r.argument[0] && r.argument[1] < 1024 && r.payload_bytes == sizeof(Wire);
        case Op::connect:
            return !r.argument[1] && ((!r.argument[0] && r.payload_bytes == sizeof(Wire)) ||
                                      (r.argument[0] == 1 && !r.payload_bytes));
        case Op::listen:
            return r.argument[0] <= INT32_MAX && !r.argument[1] && !r.payload_bytes;
        case Op::accept:
            return r.argument[0] && !r.argument[1] && !r.payload_bytes;
        case Op::send:
            return !(r.argument[0] & ~uint64_t(3)) && r.argument[1] <= 1;
        case Op::receive:
            return r.argument[0] <= maximum_data && !(r.argument[1] & ~uint64_t(3)) &&
                   !r.payload_bytes;
        case Op::shutdown:
            return r.argument[0] <= 2 && !r.argument[1] && !r.payload_bytes;
        case Op::release:
        case Op::local_name:
        case Op::peer_name:
            return !r.argument[0] && !r.argument[1] && !r.payload_bytes;
        case Op::get_option:
            return !r.argument[1] && !r.payload_bytes;
        case Op::set_option:
            return !r.argument[1];
        case Op::acknowledge:
        case Op::cancel:
            return r.argument[0] && r.argument[1] && !r.payload_bytes;
        default:
            return true;
        }
    }

    Socket* find(uint64_t id) {
        return sockets_.find(id);
    }

    void change_load(int delta) {
        auto load = __atomic_load_n(&placement_load_, __ATOMIC_RELAXED);
        __atomic_store_n(&placement_load_, delta > 0 ? load + 1 : load - 1, __ATOMIC_RELAXED);
    }

    Socket* allocate() {
        auto* socket = sockets_.create(tokens_.endpoint(owner_));
        if (socket) {
            socket->binding.owner = owner_;
            change_load(1);
        }
        return socket;
    }

    ReceivePolicy receive_policy_for(unsigned override) const {
        const auto target = override ? override : receive_window_;
        // An explicit socket setting admitted earlier survives a later reduction
        // of the default ceiling. The service hard maximum remains unchanged.
        auto ceiling = target > receive_ceiling_ ? target : receive_ceiling_;
        // Even a tiny manual receive buffer must represent at least one scaled
        // quantum. A later policy increase cannot invalidate a listener override.
        if (target < (1u << 14)) {
            const unsigned quantum = 1u << (31u - unsigned(__builtin_clz(target)));
            if (ceiling > 65535u * quantum)
                ceiling = 65535u * quantum;
        }
        return {target < 65535 ? target : 65535, ceiling, target, !override && receive_autotune_,
                override != 0};
    }

    bool funded(unsigned initial) {
        const auto chunks = Receiver::funding_chunks(initial);
        if (!chunks)
            return true;
        if (!receive_pool_)
            return false;
        if (receive_pool_->cached() >= chunks)
            return true;
        receive_pool_->request(chunks - receive_pool_->cached());
        return false;
    }

    void connection(Socket& s, uint32_t iss, ReceivePolicy policy) {
        if (!funded(policy.initial))
            transport_.fatal(); // Preparation must precede publication.
        const auto& t = s.binding.tuple;
        new (s.storage) Conn(transport_, t.local, t.peer, t.local_port, t.peer_port, iss, now_,
                             policy.initial, receive_pool_, policy.ceiling);
        s.connection = true;
        if (!s.tcp().configure_receive(policy.target ? policy.target : policy.initial,
                                       policy.automatic))
            transport_.fatal();
        s.tcp().ack_policy(ack_delay_ns_, coalesce_windows_, now_);
        s.tcp().keepalive(s.keepalive);
        s.tcp().nodelay(s.nodelay);
    }

    void destroy(Socket& s, bool reset = false) {
        const auto id = s.binding.endpoint;
        if (s.binding.listener)
            cache_.release(id);
        if (s.binding.tuple.local_port && !s.withdrawn)
            directory_.release(s.binding);
        if (s.connection) {
            s.window.detach(s.tcp(), now_);
            if (reset && !clearing_)
                s.tcp().abort(ECONNRESET, true);
            s.tcp().~Conn();
        }
        if (!s.binding.listener && !s.orphan)
            change_load(-1);
        sockets_.remove(s);
    }

    // Accept commits are published by the listener owner. The flow owner adopts
    // the cookie before servicing any new command or packet, without moving TCP
    // buffers. A committed child survives a subsequent listener close.
    bool synchronize(Socket& s) {
        if (!s.admission)
            return true;
        auto cookie = s.admission.accepted();
        if (!cookie && !s.admission.active()) {
            // Closure can follow commit between the two acquire loads.
            cookie = s.admission.accepted();
            if (!cookie) {
                destroy(s, true);
                return false;
            }
        }
        if (cookie) {
            s.cookie = cookie;
            s.published = true;
            s.admission.reset();
        }
        return true;
    }

    unsigned readiness(Socket& s) {
        if (!s.published || s.orphan)
            return 0;
        if (s.withdrawn)
            return POLLERR | POLLHUP;
        if (s.binding.listener)
            return s.listener && s.listener->readable() && !s.offer ? POLLIN : 0;
        if (!s.connection)
            return 0;
        auto& c = s.tcp();
        // A competing reader waiting for shared-window withdrawal must see
        // a fresh edge when the lease is released, even if bytes remain.
        const bool can_read = !s.offer && s.window.deadline() == UINT64_MAX;
        return ((c.readable() || c.eof()) && can_read ? POLLIN : 0) |
               (c.writable() || c.error() ? POLLOUT : 0) | (c.error() ? POLLERR : 0) |
               (c.eof() ? POLLRDHUP : 0) | (c.state() == State::closed ? POLLHUP : 0);
    }

    void state(Socket& s, socket::Message& m) {
        if (s.sequence == UINT64_MAX)
            transport_.fatal();
        m.state_endpoint = s.binding.endpoint;
        m.state_sequence = ++s.sequence;
        m.readiness = s.last_ready = readiness(s);
    }

    bool offer(Socket& s, socket::Message& m) {
        const auto token = tokens_.take();
        if (s.offer || !token)
            return false;
        s.offer = token;
        s.request = m.request.request;
        s.offered = m.request.operation;
        m.reply.outcome = socket::Outcome::offered;
        m.reply.token = token;
        return true;
    }

    int bind(Socket& s, Address ip, uint16_t port, bool privileged) {
        if (s.binding.tuple.local_port)
            return EINVAL;
        if (ip && !transport_.local(ip))
            return EADDRNOTAVAIL;
        auto value = s.binding;
        value.tuple.local = ip;
        value.tuple.local_port = port;
        const auto result = directory_.bind(value, privileged);
        if (!result)
            s.binding = value;
        return result;
    }

    static Wire address(Address ip, uint16_t port) {
        return Family::encode(ip, port);
    }

    bool finish(Socket*& s, const socket::Request& r) {
        using Op = socket::Operation;
        if (r.argument[0] == s->last_request && r.argument[1] == s->last_offer &&
            r.operation == s->last_finish)
            return true;
        if (!s->offer || r.argument[0] != s->request || r.argument[1] != s->offer)
            return false;
        const bool commit = r.operation == Op::acknowledge;
        s->last_request = s->request;
        s->last_offer = s->offer;
        s->last_finish = r.operation;
        if (s->offered == Op::create) {
            if (!commit) {
                destroy(*s);
                s = nullptr;
                return true;
            }
            s->published = true;
        } else if (s->offered == Op::receive) {
            if (commit && !s->peek && !s->tcp().consume(s->count))
                transport_.fatal();
        } else if (s->offered == Op::accept) {
            if (!s->listener || !s->listener->finish(s->accepted, commit ? s->accept_cookie : 0))
                transport_.fatal();
            if (s->withdrawn)
                s->listener->close();
            s->accepted = {};
            s->accept_cookie = 0;
        } else if (s->offered == Op::get_option && commit && s->connection &&
                   s->tcp().error() == s->offered_error)
            s->tcp().clear_error();
        s->offer = s->request = 0;
        return true;
    }

public:
    uint64_t placement_load() const {
        return __atomic_load_n(&placement_load_, __ATOMIC_RELAXED);
    }

    /** Owner-local functional evidence, read by this owner or after its join. */
    struct Counts {
        uint64_t expanded, remote_listener, stale_hints;
    };

    uint64_t receive_occupied() const {
        uint64_t bytes = 0;
        for (const auto& s : sockets_)
            if (s.connection)
                bytes += reinterpret_cast<const Conn*>(s.storage)->receive_occupied();
        return bytes;
    }

    Counts counts() const {
        return {expanded_, remote_listener_, stale_hints_};
    }

    Server(unsigned owner, Dir& directory, Transport& transport, socket::Tokens& tokens,
           ReceivePool* pool = nullptr)
        : directory_(directory), transport_(transport), tokens_(tokens), owner_(owner),
          receive_pool_(pool), cache_(directory.hash_seed()) {}

    ~Server() {
        clear();
    }

    void clear() {
        // Service/transport retirement has already joined packet producers.
        // Do not manufacture fresh output leases while draining socket backing.
        clearing_ = true;
        cache_.clear();
        while (auto* socket = sockets_.first())
            destroy(*socket);
        clearing_ = false;
    }

    bool attach_window(uint64_t endpoint, uint64_t cookie, const receive::Attachment& a) {
        auto* s = find(endpoint);
        return s && s->connection && s->cookie == cookie && !s->orphan && !s->withdrawn &&
               s->window.attach(a);
    }

    void detach_window(uint64_t endpoint, uint64_t cookie, uint64_t binding) {
        auto* s = find(endpoint);
        if (s && s->connection && s->cookie == cookie && s->window.identity() == binding)
            s->window.detach(s->tcp(), now_);
    }

    bool contains(uint64_t endpoint) {
        return find(endpoint) != nullptr;
    }

    /** Only trusted local adapters select internal; no wire field selects a realm. */
    void request(socket::Message& m, uint64_t now, bool internal = false, bool direct = false,
                 const uint8_t* window = nullptr) {
        now_ = now;
        using Op = socket::Operation;
        const auto r = m.request;
        m.reply = {socket::version,
                   r.operation,
                   socket::Outcome::completed,
                   r.request,
                   r.endpoint,
                   r.incarnation,
                   r.cookie,
                   0,
                   0,
                   0,
                   0};
        m.state_sequence = m.state_endpoint = m.readiness = 0;
        auto* s = find(r.endpoint);
        if (s && !synchronize(*s))
            s = nullptr;
        if (s && s->connection && s->cookie == r.cookie && s->internal == internal)
            s->tcp().observe_time(now);
        if (r.operation == Op::create)
            for (auto& existing : sockets_)
                if (existing.cookie == r.cookie && existing.internal == internal)
                    s = &existing;
        int error = 0;
        bool lease_busy = false;
        if (r.abi_version != socket::version || r.flags || r.reserved || !r.request || !r.cookie ||
            (window ? (!direct || r.operation != Op::send || r.argument[1])
                    : r.payload_bytes > socket::maximum_payload) ||
            !fields(r))
            error = EINVAL;
        else if (r.operation == Op::create) {
            if (s || r.endpoint || r.argument[0] != Family::tcp_kind || r.argument[1] ||
                r.payload_bytes)
                error = EINVAL;
            else {
                s = allocate();
                if (!s)
                    error = ENOBUFS;
                else {
                    s->cookie = r.cookie;
                    s->internal = internal;
                    if (!offer(*s, m)) {
                        destroy(*s);
                        s = nullptr;
                        error = EOVERFLOW;
                    } else
                        m.reply.result = s->binding.endpoint;
                }
            }
        } else if (!s || s->cookie != r.cookie || s->internal != internal || s->orphan)
            error = EBADF;
        else if (s->connection &&
                 (r.operation == Op::receive || r.operation == Op::shutdown ||
                  r.operation == Op::release) &&
                 !s->window.withdraw(s->tcp(), now, r.operation == Op::release)) {
            lease_busy = true;
            error = r.operation == Op::receive ? EAGAIN : EBUSY;
        } else if (r.operation == Op::release) {
            if (s->connection && s->tcp().state() != State::closed) {
                change_load(-1);
                s->orphan = true;
                s->published = false;
                s->tcp().orphan();
            } else {
                destroy(*s);
                s = nullptr;
            }
        } else if (r.operation == Op::acknowledge || r.operation == Op::cancel) {
            if (r.payload_bytes || !finish(s, r))
                error = EINVAL;
        } else if (!s->published)
            error = EBUSY;
        else if (s->withdrawn && r.operation != Op::get_option && r.operation != Op::local_name &&
                 r.operation != Op::peer_name)
            error = EADDRNOTAVAIL;
        else if (s->offer && !(s->offered == Op::receive && r.operation == Op::send)) {
            // Data can progress in the other direction while a reader copies.
            // Other operations must wait for this lease, not expose internal EBUSY.
            lease_busy = true;
            error = r.operation == Op::receive || r.operation == Op::send ? EAGAIN : EBUSY;
        } else if (r.operation == Op::bind || r.operation == Op::connect) {
            if (r.operation == Op::connect && r.argument[0] == 1 && !r.payload_bytes) {
                error =
                    !s->connection     ? int(ENOTCONN)
                    : s->tcp().error() ? int(s->tcp().error())
                    : s->tcp().state() == State::syn_sent || s->tcp().state() == State::syn_received
                        ? EINPROGRESS
                    : s->tcp().state() == State::closed ? ENOTCONN
                                                        : 0;
            } else if (r.payload_bytes != sizeof(Wire) || r.argument[0] ||
                       (r.operation != Op::bind && r.argument[1]))
                error = EINVAL;
            else {
                Wire a;
                memcpy(&a, m.data, sizeof(a));
                const auto ip = Family::decode(a);
                const uint16_t port = read16(a.port);
                if (!Family::valid(a) ||
                    (r.operation == Op::bind && r.argument[1] && r.argument[1] != port))
                    error = EINVAL;
                else if (s->binding.listener)
                    error = EINVAL;
                else if (s->connection)
                    error = s->tcp().connected() ? int(EISCONN) : int(EALREADY);
                else if (r.operation == Op::bind)
                    error = bind(*s, ip, port, m.uid == 0 || (port && r.argument[1] == port));
                else if (!ip || !port)
                    error = EINVAL;
                else {
                    Address source{};
                    unsigned route = 0;
                    if (!transport_.select(ip, s->binding.tuple.local, source, route))
                        error = ENETUNREACH;
                    if (!error && !funded(receive_policy_for(s->receive_override).initial))
                        error = ENOBUFS;
                    if (!error && !s->binding.tuple.local_port)
                        error = bind(*s, Address{}, 0, true);
                    if (!error) {
                        auto value = s->binding;
                        value.tuple = {source, ip, s->binding.tuple.local_port, port};
                        error = directory_.update(value);
                        if (!error) {
                            s->binding = value;
                            connection(*s, transport_.random(),
                                       receive_policy_for(s->receive_override));
                            s->tcp().active_open();
                            error = EINPROGRESS;
                        }
                    }
                }
            }
        } else if (r.operation == Op::listen) {
            if (s->connection || r.payload_bytes || r.argument[1])
                error = EINVAL;
            else {
                if (!s->binding.tuple.local_port)
                    error = bind(*s, Address{}, 0, true);
                if (!error) {
                    auto value = s->binding;
                    value.listener = true;
                    auto publication = s->listener ? s->listener : Listener::create();
                    if (!publication)
                        error = ENOMEM;
                    else {
                        error = directory_.update(value, publication);
                        if (!error) {
                            s->listener = static_cast<typename Listener::Ref&&>(publication);
                            if (!s->binding.listener)
                                change_load(-1);
                            s->binding = value;
                            s->backlog = r.argument[0] ? unsigned(r.argument[0]) : 1;
                            s->listener->configure(s->backlog, s->keepalive, s->nodelay,
                                                   s->binding.reuse, s->receive_override);
                        }
                    }
                }
            }
        } else if (r.operation == Op::accept) {
            if (!s->binding.listener)
                error = EINVAL;
            else if (!r.argument[0] || r.argument[1] || r.payload_bytes)
                error = EINVAL;
            else {
                typename Listener::Offer child;
                if (!s->listener || !s->listener->offer(child))
                    error = EAGAIN;
                else if (!offer(*s, m)) {
                    if (!s->listener->finish(child, 0))
                        transport_.fatal();
                    error = EOVERFLOW;
                } else {
                    s->accepted = child;
                    s->accept_cookie = r.argument[0];
                    m.reply.result = child.endpoint;
                    const auto a = address(child.tuple.peer, child.tuple.peer_port);
                    memcpy(m.data, &a, sizeof(a));
                    m.reply.payload_bytes = sizeof(a);
                }
            }
        } else if (r.operation == Op::local_name || r.operation == Op::peer_name) {
            if (r.payload_bytes || r.argument[0] || r.argument[1])
                error = EINVAL;
            else if (r.operation == Op::peer_name && (!s->connection || !s->tcp().connected()))
                error = ENOTCONN;
            else {
                const auto& t = s->binding.tuple;
                const auto a = r.operation == Op::local_name ? address(t.local, t.local_port)
                                                             : address(t.peer, t.peer_port);
                memcpy(m.data, &a, sizeof(a));
                m.reply.payload_bytes = sizeof(a);
            }
        } else if (r.operation == Op::send) {
            if (r.argument[1])
                error = EISCONN;
            else if (r.argument[0] & ~uint64_t(3))
                error = EINVAL;
            else if (!s->connection)
                error = ENOTCONN;
            else if (s->tcp().error()) {
                error = s->tcp().error();
                s->tcp().clear_error();
            } else {
                const long result = s->tcp().append({window ? window : m.data, r.payload_bytes});
                if (result < 0)
                    error = -result;
                else
                    m.reply.result = result;
            }
        } else if (r.operation == Op::receive) {
            if (r.argument[0] > maximum_data || r.payload_bytes || (r.argument[1] & ~uint64_t(3)))
                error = EINVAL;
            else if (!s->connection)
                error = ENOTCONN;
            else if (!r.argument[0] || s->tcp().readable() ||
                     (!s->tcp().error() && s->tcp().eof())) {
                // Empty/EOF offers still carry peer metadata. recvmsg must clear
                // output flags and commit checked address/header copyout too.
                s->count = s->tcp().copy(m.data + sizeof(typename Family::Datagram), r.argument[0]);
                s->peek = r.argument[1] & 2;
                typename Family::Datagram meta{
                    address(s->binding.tuple.peer, s->binding.tuple.peer_port), s->count, 0};
                memcpy(m.data, &meta, sizeof(meta));
                if (!offer(*s, m))
                    error = EOVERFLOW;
                else {
                    m.reply.result = s->count;
                    m.reply.payload_bytes = sizeof(meta) + s->count;
                    if (profile::active && !internal) {
                        // The kernel and direct owner have disjoint request ID
                        // spaces. Count offers here, including MSG_PEEK/retries.
                        const bool direct = r.request >> 63;
                        ++profile::active->values[direct ? profile::tcp_direct_reads
                                                         : profile::tcp_broker_reads];
                        profile::active->values[direct ? profile::tcp_direct_read_bytes
                                                       : profile::tcp_broker_read_bytes] +=
                            s->count;
                    }
                }
            } else if (s->tcp().error()) {
                error = s->tcp().error();
                s->tcp().clear_error();
            } else if (!s->tcp().eof())
                error = EAGAIN;
        } else if (r.operation == Op::shutdown) {
            if (r.argument[0] > 2 || r.argument[1] || r.payload_bytes)
                error = EINVAL;
            else if (!s->connection || !s->tcp().connected())
                error = ENOTCONN;
            else
                s->tcp().shutdown(r.argument[0]);
        } else if (r.operation == Op::get_option || r.operation == Op::set_option) {
            const auto option = r.argument[0];
            if (r.argument[1])
                error = EINVAL;
            else if (r.operation == Op::set_option) {
                unsigned value = 0;
                if (r.payload_bytes != (option == 2 || option == 3 ? 8u : 4u))
                    error = EINVAL;
                else {
                    uint64_t requested = 0;
                    memcpy(&requested, m.data, r.payload_bytes);
                    value = unsigned(requested);
                    if (option == 2) {
                        // Like other UNIX stacks, clamp tiny socket requests.
                        if (value && value < 256)
                            value = 256;
                        if (!requested || requested > receive_ceiling_ ||
                            (s->connection && !s->tcp().configure_receive(value, false)))
                            error = EINVAL;
                        else
                            s->receive_override = value;
                    } else if (option == 6 && !s->binding.tuple.local_port)
                        s->binding.reuse = value != 0;
                    else if (option == 4) {
                        s->keepalive = value != 0;
                        if (s->connection)
                            s->tcp().keepalive(s->keepalive);
                    } else if (option == 5) {
                        s->nodelay = value != 0;
                        if (s->connection)
                            s->tcp().nodelay(s->nodelay);
                    } else
                        error = ENOPROTOOPT;
                    if (!error && s->listener)
                        s->listener->configure(s->backlog, s->keepalive, s->nodelay,
                                               s->binding.reuse, s->receive_override);
                }
            } else if (r.payload_bytes)
                error = EINVAL;
            else {
                uint64_t value = 0;
                if (option == 1)
                    value = s->connection ? s->tcp().error() : 0;
                else if (option == 2) // SO_RCVBUF in the native socket protocol.
                    value = s->receive_override ? s->receive_override
                            : s->connection     ? s->tcp().receive_limit()
                                                : receive_window_;
                else if (option == 3) // SO_SNDBUF.
                    value = 32768;
                else if (option == 6)
                    value = s->binding.reuse;
                else if (option == 4)
                    value = s->keepalive;
                else if (option == 5)
                    value = s->nodelay;
                else
                    error = ENOPROTOOPT;
                if (!error) {
                    m.reply.payload_bytes = option == 2 || option == 3 ? 8 : 4;
                    memcpy(m.data, &value, m.reply.payload_bytes);
                    if (option == 1) {
                        s->offered_error = value;
                        if (!offer(*s, m))
                            error = EOVERFLOW;
                    }
                }
            }
        } else
            error = ENOTSUP;
        if (error) {
            m.reply.error = error;
            m.reply.outcome =
                lease_busy ? socket::Outcome::rejected_no_effect : socket::Outcome::completed;
            m.reply.token = m.reply.result = m.reply.payload_bytes = 0;
        }
        // A successful direct send returns its byte count through the shared
        // lane. Only a change to poll readiness needs a separate kernel wake.
        // All offer releases and mediated replies keep their sequence fences.
        if (s && (!direct || r.operation != Op::send || error || readiness(*s) != s->last_ready))
            state(*s, m);
    }

    /** Immutable input pin belongs to caller until return. Cache expansion is
     * transactional: reserve socket, publish tuple, then consume the SYN entry. */
    void input(uint64_t endpoint, const Tuple& tuple, const Segment& segment, uint64_t now) {
        now_ = now;
        auto* s = find(endpoint);
        if (s && !synchronize(*s))
            s = nullptr;
        if (s && s->connection && s->binding.tuple == tuple) {
            s->tcp().input(segment, now);
            return;
        }
        // Input may have been queued using a listener hint before its final ACK
        // published a full tuple. Revalidate that exact listener-child lineage;
        // never deliver a stale endpoint hint to an unrelated reused tuple.
        Binding expanded;
        if (directory_.lookup(tuple, expanded) && !expanded.listener && expanded.owner == owner_) {
            auto* child = find(expanded.endpoint);
            if (child && child->parent == endpoint && synchronize(*child) && child->connection &&
                child->binding.tuple == tuple) {
                if (stale_hints_ != UINT64_MAX)
                    ++stale_hints_;
                child->tcp().input(segment, now);
                return;
            }
        }
        // A listener publication is immutable in identity. Handshake work may
        // run on any flow owner; only its bounded accept ledger is shared.
        auto listener = directory_.listener(endpoint, tuple);
        if (listener && !listener->closed()) {
            if (auto* entry = cache_.acknowledged(tuple, segment)) {
                if (entry->listener != endpoint || !entry->ticket.active())
                    return;
                // Retain the SYN and its timer for another ACK if the queue
                // is full or preparation cannot publish the child.
                if (!entry->ticket.prepare())
                    return;
                auto* child = allocate();
                if (!child) {
                    entry->ticket.cancel_prepare();
                    return;
                }
                child->binding.tuple = tuple;
                const auto policy = entry->ticket.policy();
                child->keepalive = policy & (1u << 8);
                child->nodelay = policy & (1u << 9);
                child->binding.reuse = policy & (1u << 10);
                child->receive_override = entry->receive.manual ? entry->receive.target : 0;
                if (directory_.child(endpoint, child->binding)) {
                    entry->ticket.cancel_prepare();
                    destroy(*child);
                    return;
                }
                child->parent = endpoint;
                // Same owner: release the half-open reservation directly into
                // the receive ring, with no allocation or intervening callback.
                entry->funding.reset();
                connection(*child, entry->iss, entry->receive);
                const auto elapsed = now >= entry->sent_at ? now - entry->sent_at : 0;
                const auto rtt = entry->sent && !entry->retransmitted && now >= entry->sent_at
                                     ? (elapsed ? elapsed : 1)
                                     : 0;
                child->tcp().established(entry->syn_segment(), segment, rtt);
                child->admission = static_cast<typename Listener::Ticket&&>(entry->ticket);
                cache_.erase(*entry);
                child->tcp().input(segment, now);
                if (!child->admission.complete(child->binding.endpoint, tuple))
                    destroy(*child, true);
                else {
                    if (expanded_ != UINT64_MAX)
                        ++expanded_;
                    if (tokens_.owner(endpoint) != owner_ && remote_listener_ != UINT64_MAX)
                        ++remote_listener_;
                }
            } else if ((segment.header.flags & (syn | ack | rst | fin)) == syn) {
                if (cache_.find(tuple))
                    cache_.insert(endpoint, tuple, segment, 0, now, transport_);
                else {
                    auto ticket = Listener::reserve(listener);
                    if (ticket) {
                        const auto receive = receive_policy_for(ticket.policy() >> 11);
                        cache_.insert(endpoint, tuple, segment, transport_.random(), now,
                                      transport_, static_cast<typename Listener::Ticket&&>(ticket),
                                      receive, receive_pool_);
                    }
                }
            } else if ((segment.header.flags & ack) && !(segment.header.flags & rst)) {
                if (now - reset_epoch_ >= second) {
                    resets_ = 0;
                    reset_epoch_ = now;
                }
                if (resets_ < 32) {
                    ++resets_;
                    const Header reset{tuple.local_port,
                                       tuple.peer_port,
                                       segment.header.acknowledgement,
                                       0,
                                       0,
                                       0,
                                       rst};
                    transport_.emit(tuple.local, tuple.peer, reset, {}, {});
                }
            } else if (segment.header.flags & rst) {
                auto* entry = cache_.find(tuple);
                if (entry && entry->listener == endpoint &&
                    segment.header.sequence == entry->irs + 1)
                    cache_.erase(*entry);
            }
        }
    }

    void error(uint64_t endpoint, const Tuple& tuple, uint32_t sequence, unsigned value,
               uint16_t mtu) {
        auto* s = find(endpoint);
        if (s && s->connection && s->binding.tuple == tuple)
            s->tcp().path_error(sequence, value, mtu);
    }

    /** Owner paused at a callback boundary: concrete local bindings pin addresses. */
    template <class Local> bool configuration_allowed(Local local) const {
        for (const auto& socket : sockets_)
            if (!socket.withdrawn && socket.binding.tuple.local &&
                !local(socket.binding.tuple.local))
                return false;
        return cache_.configuration_allowed(local);
    }

    template <class Local, class Publish> void withdraw(Local local, Publish publish) {
        cache_.withdraw(local);
        for (auto& s : sockets_) {
            if (s.withdrawn || !s.binding.tuple.local || local(s.binding.tuple.local))
                continue;
            const bool close_listener = !(s.offer && s.offered == socket::Operation::accept);
            if (s.binding.tuple.local_port)
                directory_.release(s.binding, close_listener);
            if (s.connection)
                s.window.detach(s.tcp(), now_);
            s.withdrawn = true;
            s.admission.withdraw();
            if (s.listener && close_listener)
                s.listener->close();
            if (s.connection)
                s.tcp().abort(EADDRNOTAVAIL);
            if (s.published && !s.orphan) {
                socket::Message m;
                state(s, m);
                publish(m);
            }
        }
    }

    bool is_listener(uint64_t endpoint) {
        auto* s = find(endpoint);
        return s && bool(s->listener);
    }

    /// Future handshakes only; cached SYNs and live connections retain their
    /// initial credit and scale policy across runtime default changes.
    /// @pre The caller validated 32768 <= bytes <= 65535.
    void receive_window(unsigned bytes) {
        receive_window_ = bytes;
    }

    /// Future handshakes only; live/cache policies are immutable snapshots.
    bool receive_policy(ReceivePolicy policy) {
        if (!policy.valid() || policy.ceiling > Receiver::capacity)
            return false;
        receive_window_ = policy.target ? policy.target : policy.initial;
        receive_ceiling_ = policy.ceiling;
        receive_autotune_ = policy.automatic;
        return true;
    }

    /// Called at the runtime owner boundary; no foreign connection state escapes.
    void ack_policy(uint64_t delay_ns, bool windows, uint64_t now) {
        if (delay_ns == ack_delay_ns_ && windows == coalesce_windows_)
            return;
        now_ = now;
        ack_delay_ns_ = delay_ns;
        coalesce_windows_ = windows;
        for (auto& socket : sockets_)
            if (socket.connection)
                socket.tcp().ack_policy(delay_ns, windows, now);
    }

    uint64_t next_deadline() {
        uint64_t result = cache_.next_deadline();
        for (auto& s : sockets_) {
            if (!s.connection)
                continue;
            if (s.window.deadline() < result)
                result = s.window.deadline();
            const auto next = s.tcp().next_deadline();
            if (next < result)
                result = next;
        }
        return result;
    }

    template <class Publish> void tick(uint64_t now, Publish publish) {
        if (!sockets_.first() && !cache_.size())
            return;
        now_ = now;
        cache_.tick(now, transport_);
        // Synchronization or orphan retirement can destroy the current endpoint.
        for (auto* socket = sockets_.first(); socket;) {
            auto& s = *socket;
            socket = s.next;
            if (!synchronize(s))
                continue;
            bool released = false;
            if (s.connection) {
                if (s.window.deadline() != UINT64_MAX)
                    released = s.window.withdraw(s.tcp(), now);
                else if (!s.offer && !s.orphan && !s.withdrawn)
                    s.window.refresh(s.tcp());
                s.tcp().tick(now);
            }
            if (s.orphan && s.tcp().state() == State::closed) {
                destroy(s);
                continue;
            }
            if (s.published && (released || readiness(s) != s.last_ready)) {
                socket::Message m;
                state(s, m);
                publish(m);
            }
        }
    }
};
}

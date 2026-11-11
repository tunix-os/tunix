#pragma once
#include "transaction.hpp"
#include "tcp_frame.hpp"
#include <tunix/network_socket.hpp>
#include <errno.h>
#include <poll.h>
#include <new>

namespace network::resolver {
/** One deferred transport notification. Packet backing is borrowed until the next
 * poll/stop on this adapter. Dispatch it synchronously into Transaction before
 * advancing the adapter; no callback runs from a socket engine or start().
 */
struct SocketEvent {
    Attempt attempt;     ///< Value identity checked by Transaction, never an object pointer.
    Transport transport; ///< Must match the accepted UDP/TCP attempt.
    Server server;       ///< Frozen endpoint and link/generation selection.
    View packet;         ///< Borrowed adapter backing; empty on transport failure.
    bool failed{};       ///< Route to Transaction::failed instead of parsing packet data.
};

/** Prepaid owner-local bridge into Tunix's native UDP/TCP socket engines.
 * Backend provides token(), random(), admit(Server, source), request(Transport,
 * Message&, now) and fatal(). admit rechecks the frozen link/generation against
 * current routes and supplies an exact local source. request invokes the local
 * engine directly: it never invokes libc sockets, kernel broker RPC, or a peer
 * owner. Readiness publications for these endpoints must pass through observe().
 *
 * Every admitted attempt has its own unpredictable explicitly bound source port.
 * Message offers are copied then acknowledged synchronously. TCP framing storage
 * is prepaid per slot; slot reuse never lends buffers to orphaned TCP state.
 * stop releases the local registration; TCP orphans and NIC backing retain their
 * independent existing retirement charges. Destroy only after stop_all().
 */
template <class Backend, unsigned Capacity = 4> class SocketTransport {
    static_assert(Capacity && Capacity <= 64);
    static constexpr size_t maximum_query = 512;
    static constexpr uint64_t retry_ns = 1000000;

    struct Slot {
        Attempt attempt;
        Transport transport = Transport::udp;
        Server server;
        uint64_t endpoint{}, cookie{}, sequence{}, retry_at{};
        unsigned ready{};
        bool active{}, connecting{}, failed{};
        uint8_t query[maximum_query + 2];
        size_t size{}, sent{}, packet_size{}, incoming_at{}, incoming_size{};
        uint8_t incoming[4096];
        uint8_t packet[65535];
        TcpFrame frame{packet, sizeof(packet)};
    } slots_[Capacity];

    Backend& backend_;
    unsigned cursor_{};

    static uint64_t retry(uint64_t now) {
        return now > UINT64_MAX - retry_ns ? UINT64_MAX : now + retry_ns;
    }

    void prepare(Slot& s, socket::Message& m, socket::Operation operation) {
        m = {};
        const auto request = backend_.token();
        if (!request)
            backend_.fatal(); // Exhaustion cannot turn cleanup into an ID replay.
        m.request = {socket::version, operation, 0, request, s.endpoint, 1, s.cookie, 0, 0, {}};
        m.uid = 1; // Internal DNS endpoints never require privileged binds.
    }

    void invoke(Slot& s, socket::Message& m, uint64_t now) {
        if (s.server.ipv6) {
            if constexpr (requires { backend_.request6(s.transport, m, now); }) backend_.request6(s.transport, m, now);
            else backend_.fatal();
        } else backend_.request(s.transport, m, now);
        if (m.state_endpoint == s.endpoint && m.state_sequence > s.sequence) {
            s.sequence = m.state_sequence;
            s.ready = unsigned(m.readiness);
        }
    }

    void commit(Slot& s, const socket::Message& offered, uint64_t now) {
        socket::Message ack;
        prepare(s, ack, socket::Operation::acknowledge);
        ack.request.argument[0] = offered.reply.request;
        ack.request.argument[1] = offered.reply.token;
        invoke(s, ack, now);
        if (ack.reply.error)
            backend_.fatal(); // Trusted local engines cannot lose an unshared offer.
    }

    void release(Slot& s, uint64_t now) {
        if (s.endpoint) {
            socket::Message m;
            prepare(s, m, socket::Operation::release);
            invoke(s, m, now);
            if (m.reply.error)
                backend_.fatal();
        }
        s.active = false;
        s.endpoint = 0;
    }

    static socket::Address address(uint32_t ip, uint16_t port) {
        socket::Address a{};
        for (unsigned i = 0; i < 4; ++i)
            a.address[i] = uint8_t(ip >> (24 - i * 8));
        write16(a.port, port);
        return a;
    }

    void bind_message(Slot& s, socket::Message& m, socket::Operation op, uint32_t ip, uint16_t port,
                      uint64_t now) {
        prepare(s, m, op);
        const auto a = address(ip, port);
        memcpy(m.data, &a, sizeof(a));
        m.request.payload_bytes = sizeof(a);
        invoke(s, m, now);
    }

    void bind_message(Slot& s, socket::Message& m, socket::Operation op, Scoped6 ip,
                      uint16_t port, uint64_t now) {
        prepare(s, m, op);
        const auto a = IPv6Family::encode(ip, port);
        memcpy(m.data, &a, sizeof(a));
        m.request.payload_bytes = sizeof(a);
        invoke(s, m, now);
    }

    bool feed(Slot& s) {
        size_t consumed = 0;
        const auto state =
            s.frame.feed({s.incoming + s.incoming_at, s.incoming_size - s.incoming_at}, consumed);
        s.incoming_at += consumed;
        if (state == TcpFrame::State::malformed || state == TcpFrame::State::capacity)
            return s.failed = true;
        return state == TcpFrame::State::complete;
    }

    bool advance(Slot& s, uint64_t now) {
        if (s.transport == Transport::tcp) {
            if (s.frame.state() == TcpFrame::State::complete && !s.frame.release())
                backend_.fatal();
            if (s.incoming_at < s.incoming_size && feed(s))
                return true;
        }
        socket::Message m;
        if (s.connecting) {
            if (!(s.ready & (POLLOUT | POLLERR | POLLHUP)))
                return false;
            prepare(s, m, socket::Operation::connect);
            m.request.argument[0] = 1; // Native connection status probe, no second connect.
            invoke(s, m, now);
            if (m.reply.error == EINPROGRESS)
                return false;
            if (m.reply.error)
                return s.failed = true;
            s.connecting = false;
        }
        if (s.sent < s.size) {
            prepare(s, m, socket::Operation::send);
            if (s.transport == Transport::udp)
                m.request.argument[0] = socket::internal_atomic_datagram;
            m.request.payload_bytes = s.size - s.sent;
            memcpy(m.data, s.query + s.sent, m.request.payload_bytes);
            invoke(s, m, now);
            if (m.reply.error == EAGAIN) {
                s.retry_at = retry(now);
                return false;
            }
            if (m.reply.error || !m.reply.result || m.reply.result > s.size - s.sent ||
                (s.transport == Transport::udp && m.reply.result != s.size))
                return s.failed = true;
            s.sent += m.reply.result;
            if (s.sent < s.size)
                return false; // A bounded next turn resumes a partial TCP append.
        }
        if (!(s.ready & (POLLIN | POLLERR | POLLHUP)))
            return false;
        prepare(s, m, socket::Operation::receive);
        m.request.argument[0] = 4096;
        invoke(s, m, now);
        if (m.reply.error == EAGAIN) {
            s.ready &= ~POLLIN;
            s.retry_at = retry(now);
            return false;
        }
        if (m.reply.error)
            return s.failed = true;
        const auto prefix = s.server.ipv6 ? sizeof(socket::Datagram6) : sizeof(socket::Datagram);
        if (m.reply.outcome != socket::Outcome::offered || m.reply.payload_bytes < prefix ||
            m.reply.result > 4096 || m.reply.payload_bytes != prefix + m.reply.result) backend_.fatal();
        bool matched;
        uint32_t flags, original;
        if (s.server.ipv6) {
            socket::Datagram6 meta;
            memcpy(&meta, m.data, sizeof(meta));
            const auto expected = IPv6Family::encode({s.server.address6,
                s.server.address6.link_local() ? uint32_t(s.server.link) : 0}, s.server.port);
            matched = !memcmp(&meta.peer, &expected, sizeof(expected));
            flags = meta.flags;
            original = meta.original_length;
        } else {
            socket::Datagram meta;
            memcpy(&meta, m.data, sizeof(meta));
            const auto expected = address(s.server.address, s.server.port);
            matched = !memcmp(&meta.peer, &expected, sizeof(expected));
            flags = meta.flags;
            original = meta.original_length;
        }
        if (!matched || flags || original != m.reply.result || !m.reply.result) {
            commit(s, m, now);
            return s.failed = true;
        }
        if (s.transport == Transport::udp) {
            memcpy(s.packet, m.data + prefix, m.reply.result);
            s.packet_size = m.reply.result;
            commit(s, m, now);
            return true;
        }
        memcpy(s.incoming, m.data + prefix, m.reply.result);
        s.incoming_at = 0;
        s.incoming_size = m.reply.result;
        commit(s, m, now);
        return feed(s); // Preserve any coalesced next-frame suffix for a later turn.
    }

public:
    explicit SocketTransport(Backend& backend) : backend_(backend) {}

    SocketTransport(const SocketTransport&) = delete;
    SocketTransport& operator=(const SocketTransport&) = delete;

    /** Nonblocking admission copies query bytes; rejected starts retain no endpoint. */
    Submission start(Attempt attempt, Transport transport, const Server& server, View query,
                     uint64_t now) {
        if (!attempt.request || !attempt.serial || !server.valid() || !query.data ||
            query.size < 12 || query.size > maximum_query ||
            (transport != Transport::udp && transport != Transport::tcp))
            return Submission::failed;
        Slot* slot = nullptr;
        for (auto& s : slots_) {
            if (s.active && s.attempt == attempt)
                return Submission::failed;
            if (!s.active && !slot)
                slot = &s;
        }
        if (!slot)
            return Submission::blocked;
        uint32_t source = 0;
        Scoped6 source6;
        if (server.ipv6) {
            if constexpr (requires { backend_.admit(server, source6); }) {
                if (!backend_.admit(server, source6) || !source6) return Submission::failed;
            } else return Submission::failed;
        } else if (!backend_.admit(server, source) || !source) return Submission::failed;
        auto& s = *slot;
        s.attempt = attempt;
        s.transport = transport;
        s.server = server;
        s.endpoint = s.sequence = s.retry_at = 0;
        s.ready = 0;
        s.active = s.connecting = s.failed = false;
        s.sent = s.packet_size = s.incoming_at = s.incoming_size = 0;
        s.cookie = backend_.token();
        if (!s.cookie)
            return Submission::failed;
        s.frame.~TcpFrame();
        new (&s.frame) TcpFrame(s.packet, sizeof(s.packet));
        s.size = query.size + (transport == Transport::tcp ? 2 : 0);
        if (transport == Transport::tcp)
            write16(s.query, query.size);
        memcpy(s.query + (transport == Transport::tcp ? 2 : 0), query.data, query.size);
        socket::Message m;
        prepare(s, m, socket::Operation::create);
        m.request.argument[0] = server.ipv6 ? (transport == Transport::tcp ? 5 : 6) : (transport == Transport::tcp ? 1 : 2);
        invoke(s, m, now);
        if (m.reply.error)
            return m.reply.error == ENOBUFS || m.reply.error == ENOMEM || m.reply.error == EAGAIN
                       ? Submission::blocked
                       : Submission::failed;
        if (m.reply.outcome != socket::Outcome::offered || !m.reply.result)
            backend_.fatal();
        s.endpoint = m.reply.result;
        s.active = true;
        commit(s, m, now);
        bool bound = false;
        for (unsigned tries = 0; tries < 8; ++tries) {
            const auto port = uint16_t(49152 + (backend_.random() & 16383));
            if (server.ipv6) bind_message(s, m, socket::Operation::bind, source6, port, now);
            else bind_message(s, m, socket::Operation::bind, source, port, now);
            if (!m.reply.error) {
                bound = true;
                break;
            }
            if (m.reply.error != EADDRINUSE)
                break;
        }
        if (!bound) {
            release(s, now);
            return m.reply.error == EADDRINUSE ? Submission::blocked : Submission::failed;
        }
        if (server.ipv6)
            bind_message(s, m, socket::Operation::connect,
                         Scoped6{server.address6, server.address6.link_local() ? uint32_t(server.link) : 0}, server.port, now);
        else bind_message(s, m, socket::Operation::connect, server.address, server.port, now);
        if (m.reply.error && m.reply.error != EINPROGRESS) {
            release(s, now);
            return Submission::failed;
        }
        s.connecting = m.reply.error == EINPROGRESS;
        return Submission::accepted;
    }

    /** Consume internal readiness without publishing it to the kernel FD broker. */
    bool observe(const socket::Message& m) {
        for (auto& s : slots_)
            if (s.active && s.endpoint == m.state_endpoint) {
                if (m.state_sequence > s.sequence) {
                    s.sequence = m.state_sequence;
                    s.ready = unsigned(m.readiness);
                    s.retry_at = 0;
                }
                return true;
            }
        return false;
    }

    /** At most budget slots advance, with at most one receive per selected slot. */
    bool poll(uint64_t now, unsigned budget, SocketEvent& event) {
        for (unsigned n = 0; n < budget && n < Capacity; ++n) {
            auto& s = slots_[cursor_];
            cursor_ = (cursor_ + 1) % Capacity;
            if (!s.active || s.failed || now < s.retry_at)
                continue;
            if (advance(s, now)) {
                event = {s.attempt, s.transport, s.server,
                         s.failed                        ? View{}
                         : s.transport == Transport::udp ? View{s.packet, s.packet_size}
                                                         : s.frame.message(),
                         s.failed};
                return true;
            }
        }
        return false;
    }

    /** Withdraw exactly one local producer; stale/duplicate stops have no effects. */
    bool stop(Attempt attempt, uint64_t now) {
        for (auto& s : slots_)
            if (s.active && s.attempt == attempt) {
                release(s, now);
                return true;
            }
        return false;
    }

    /** Retire all local registrations before destroying adapter or socket engines. */
    void stop_all(uint64_t now) {
        for (auto& s : slots_)
            if (s.active)
                release(s, now);
    }

    /** Zero means runnable, UINT64_MAX means readiness/transaction events only. */
    uint64_t next_deadline() const {
        uint64_t due = UINT64_MAX;
        for (const auto& s : slots_)
            if (s.active && !s.failed &&
                ((!s.connecting && s.sent < s.size) || s.incoming_at < s.incoming_size ||
                 (s.connecting && (s.ready & POLLOUT)) ||
                 (s.ready & (POLLIN | POLLERR | POLLHUP)))) {
                if (s.retry_at < due)
                    due = s.retry_at;
            }
        return due;
    }
};
}

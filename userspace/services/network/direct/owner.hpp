// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/network_direct.hpp>
#include <tunix/network_receive.hpp>
#include <tunix/abi.h>
#include <string.h>
#include <tunix/internal/object_index.hpp>
#include <new>
#include <stdlib.h>

namespace network::direct {
/** Owner-local mapping ledger. Only copied kernel ATTACH commands admit pointers.
 * Shared requests cannot choose a socket, cookie, incarnation or operation ID in
 * the socket broker. Every shared input is copied before validation/use.
 * Exposed reads expire by consuming their lease, never by making bytes replayable.
 */
class Owner {
    struct Binding {
        tunix::internal::ObjectNode index;
        Binding *previous{}, *next{};
        Attachment mapping{};
        uint64_t endpoint{}, cookie{}, incarnation{}, offer{}, offered_request{}, expires{};
        const uint8_t* transmit{};
        unsigned transmit_bytes{};
        bool poisoned{};
    };

    tunix::internal::ObjectIndex bindings_;
    Binding *first_{}, *last_{}, *poll_cursor_{};

    Binding* find(uint64_t identity) const {
        const auto* node = bindings_.find(identity);
        return node ? static_cast<Binding*>(node->object) : nullptr;
    }

    void erase(Binding& b) {
        bindings_.remove(b.index);
        if (b.previous)
            b.previous->next = b.next;
        else
            first_ = b.next;
        if (b.next)
            b.next->previous = b.previous;
        else
            last_ = b.previous;
        if (poll_cursor_ == &b)
            poll_cursor_ = b.next ? b.next : first_;
        b.~Binding();
        free(&b);
    }

    uint64_t next_request_ = uint64_t(1) << 63;
    socket::Message message_;
    Request snapshot_;
    Response response_;

    // Broker payload is length-delimited. Only initialized bytes inside the
    // declared prefix are consumed or returned to a client.
    void reset_message() {
        memset(static_cast<void*>(&message_), 0, offsetof(socket::Message, data));
    }

    template <class Run>
    void command(Binding& b, socket::Operation operation, Run& run,
                 const uint8_t* window = nullptr) {
        if (next_request_ < (uint64_t(1) << 63)) {
            b.poisoned = true;
            message_.reply.error = TU_EOVERFLOW;
            return;
        }
        message_.request.abi_version = socket::version;
        message_.request.operation = operation;
        message_.request.request = next_request_++;
        message_.request.endpoint = b.endpoint;
        message_.request.cookie = b.cookie;
        message_.request.incarnation = b.incarnation;
        // Exhaustion is terminal, never wrap into the kernel request namespace.
        if (!next_request_)
            b.poisoned = true;
        if constexpr (requires { run(message_, window); })
            run(message_, window);
        else
            run(message_); // Control-only adapters never submit a window.
    }

    template <class Run> bool finish(Binding& b, bool consume, Run& run) {
        if (!b.offer)
            return false;
        reset_message();
        message_.request.argument[0] = b.offered_request;
        message_.request.argument[1] = b.offer;
        command(b, consume ? socket::Operation::acknowledge : socket::Operation::cancel, run);
        const bool okay = !message_.reply.error;
        b.offer = b.offered_request = b.expires = 0;
        if (!okay)
            b.poisoned = true;
        return okay;
    }

    template <class Run, class Clock> void execute(Binding& b, Clock& clock, Run& run) {
        auto& r = snapshot_;
        memset(static_cast<void*>(&response_), 0, offsetof(Response, data));
        response_.datagram6 = {};
        response_.result = -TU_EINVAL;
        if (r.reserved || r.destination > 1 || r.peer.reserved[0] || r.peer.reserved[1])
            return;
        auto* control = reinterpret_cast<const tunix_service_control_page*>(b.mapping.control);
        if (r.operation == Operation::commit || r.operation == Operation::cancel) {
            if (r.size || r.count || r.flags || r.destination || !b.offer || r.token != b.offer)
                return;
            response_.result = finish(b, r.operation == Operation::commit, run) ? 0 : -TU_EIO;
            return;
        }
        if (b.offer) {
            response_.result = -TU_EBUSY;
            return;
        }
        if (r.token)
            return;
        if (r.operation == Operation::send_window) {
            if (!(control->rights & TU_RIGHT_WRITE)) {
                response_.result = -TU_EPERM;
                return;
            }
            if (!b.transmit || !r.size || r.size > b.transmit_bytes || r.count || r.destination ||
                (r.flags & ~(TU_MSG_DONTWAIT | TU_MSG_NOSIGNAL)))
                return;
            // Only the owner-private call receives this bounded pointer. TCP
            // copies accepted bytes directly into its retransmission storage.
            message_.request.argument[0] = 1 | ((r.flags & TU_MSG_NOSIGNAL) ? 2 : 0);
            message_.request.payload_bytes = r.size;
            if constexpr (requires { run(message_, b.transmit); }) {
                command(b, socket::Operation::send, run, b.transmit);
                if (message_.reply.result > r.size) {
                    b.poisoned = true;
                    response_.result = -TU_EIO;
                } else
                    response_.result = message_.reply.error ? -long(message_.reply.error)
                                                            : long(message_.reply.result);
            }
            return;
        }
        if (r.operation == Operation::send) {
            if (!(control->rights & TU_RIGHT_WRITE)) {
                response_.result = -TU_EPERM;
                return;
            }
            if (r.flags & ~(TU_MSG_DONTWAIT | TU_MSG_NOSIGNAL))
                return;
            if (!r.count || r.count > chunks ||
                ((b.mapping.kind == 2 || b.mapping.kind == 6) && r.count != 1))
                return;
            unsigned total = 0;
            for (unsigned i = 0; i < chunks; ++i) {
                if (i >= r.count) {
                    if (r.lengths[i])
                        return;
                    continue;
                }
                if (r.lengths[i] >
                        ((b.mapping.kind == 1 || b.mapping.kind == 5) ? chunk_bytes : capacity) ||
                    r.lengths[i] > capacity - total)
                    return;
                total += r.lengths[i];
            }
            if (r.size != total)
                return;
            // The private snapshot is contiguous. Chunk lengths describe the
            // accepted prefix to libc; they are not TCP record boundaries.
            // Submit once so TCP_NODELAY cannot flush each 896-byte piece.
            static_assert(capacity + sizeof(socket::Address6) <= socket::maximum_payload);
            reset_message();
            message_.request.argument[0] = 1 | ((r.flags & TU_MSG_NOSIGNAL) ? 2 : 0);
            message_.request.argument[1] = r.destination;
            const bool ipv6 = b.mapping.kind == 5 || b.mapping.kind == 6;
            const unsigned prefix = r.destination ? (ipv6 ? sizeof(r.peer6) : sizeof(r.peer)) : 0;
            if (prefix) {
                if (ipv6)
                    memcpy(message_.data, &r.peer6, prefix);
                else
                    memcpy(message_.data, &r.peer, prefix);
            }
            memcpy(message_.data + prefix, r.data, total);
            message_.request.payload_bytes = prefix + total;
            command(b, socket::Operation::send, run);
            if (message_.reply.error) {
                response_.result = -long(message_.reply.error);
                return;
            }
            const auto sent = message_.reply.result;
            if (sent > total) {
                b.poisoned = true;
                response_.result = -TU_EIO;
                return;
            }
            response_.result = sent;
            unsigned offset = 0;
            for (unsigned i = 0; i < r.count; ++i) {
                if (sent == offset && sent != total && r.lengths[i])
                    break;
                ++response_.completed;
                offset += r.lengths[i];
                if (sent < offset)
                    break;
            }
        } else if (r.operation == Operation::receive) {
            if (!(control->rights & TU_RIGHT_READ)) {
                response_.result = -TU_EPERM;
                return;
            }
            if (r.count || r.destination || r.size > capacity ||
                (r.flags & ~(TU_MSG_DONTWAIT | TU_MSG_PEEK | TU_MSG_TRUNC)))
                return;
            if ((b.mapping.kind == 1 || b.mapping.kind == 5) && (r.flags & TU_MSG_TRUNC)) {
                response_.result = -TU_ENOTSUP;
                return;
            }
            reset_message();
            message_.request.argument[0] = r.size;
            message_.request.argument[1] =
                1 | ((r.flags & TU_MSG_PEEK) ? 2 : 0) | ((r.flags & TU_MSG_TRUNC) ? 4 : 0);
            command(b, socket::Operation::receive, run);
            if (message_.reply.error) {
                response_.result = -long(message_.reply.error);
                return;
            }
            if (message_.reply.outcome == socket::Outcome::completed && !message_.reply.result &&
                !message_.reply.payload_bytes && !message_.reply.token) {
                response_.result = 0;
                return;
            }
            const bool ipv6 = b.mapping.kind == 5 || b.mapping.kind == 6;
            const unsigned prefix = ipv6 ? sizeof(socket::Datagram6) : sizeof(socket::Datagram);
            if (message_.reply.outcome != socket::Outcome::offered || !message_.reply.token ||
                message_.reply.payload_bytes < prefix ||
                message_.reply.payload_bytes > prefix + r.size) {
                b.poisoned = true;
                response_.result = -TU_EIO;
                return;
            }
            b.offer = message_.reply.token;
            b.offered_request = message_.reply.request;
            b.expires = clock() + 5000000000ull;
            response_.token = b.offer;
            response_.result = message_.reply.result;
            response_.size = message_.reply.payload_bytes - prefix;
            if (ipv6)
                memcpy(&response_.datagram6, message_.data, prefix);
            else
                memcpy(&response_.datagram, message_.data, prefix);
            memcpy(response_.data, message_.data + prefix, response_.size);
        }
    }

public:
    /// The default reserves the upper ID half; an explicit seed supports wrap-boundary tests.
    explicit Owner(uint64_t first_request = uint64_t(1) << 63) : next_request_(first_request) {}

    Owner(const Owner&) = delete;
    Owner& operator=(const Owner&) = delete;

    /** Kernel commands are serialized on this owner alongside socket operations.
     * Detach consumes an exposed read before dropping every pointer; its successful
     * reply is the kernel's proof that server virtual addresses may be reclaimed. */
    ~Owner() {
        while (first_)
            erase(*first_);
    }

    template <class Run> bool control(socket::Message& m, Run& run) {
        const auto r = m.request;
        if (r.operation != socket::Operation::attach_direct &&
            r.operation != socket::Operation::detach_direct &&
            r.operation != socket::Operation::attach_transmit_window)
            return false;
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
        if (r.operation == socket::Operation::attach_transmit_window) {
            receive::Attachment a{};
            if (r.payload_bytes == sizeof(a))
                memcpy(&a, m.data, sizeof(a));
            auto* b = find(a.identity);
            if (b && b->endpoint == r.endpoint && b->cookie == r.cookie &&
                b->incarnation == r.incarnation && a.cursor && !a.data && !a.reserved &&
                !b->transmit && (b->mapping.kind == 1 || b->mapping.kind == 5) && a.pages &&
                a.pages <= receive::maximum_pages) {
                b->transmit = reinterpret_cast<const uint8_t*>(a.cursor);
                b->transmit_bytes = a.pages * receive::page;
                return true;
            }
            m.reply.error = TU_EBUSY;
            return true;
        }
        if (r.operation == socket::Operation::attach_direct) {
            Attachment a{};
            if (r.payload_bytes != sizeof(a)) {
                m.reply.error = TU_EINVAL;
                return true;
            }
            memcpy(&a, m.data, sizeof(a));
            if (!a.identity || !a.control || !a.request || !a.response || a.reserved ||
                (a.kind != 1 && a.kind != 2 && a.kind != 5 && a.kind != 6)) {
                m.reply.error = TU_EINVAL;
                return true;
            }
            if (find(a.identity)) {
                m.reply.error = TU_EBUSY;
                return true;
            }
            auto* storage = malloc(sizeof(Binding));
            if (!storage) {
                m.reply.error = TU_ENOMEM;
                return true;
            }
            auto& b = *new (storage) Binding{};
            b.mapping = a;
            b.endpoint = r.endpoint;
            b.cookie = r.cookie;
            b.incarnation = r.incarnation;
            bindings_.insert(b.index, a.identity, &b);
            b.previous = last_;
            if (last_)
                last_->next = &b;
            else
                first_ = &b;
            last_ = &b;
        } else {
            auto* b = find(r.argument[0]);
            if (b && b->endpoint == r.endpoint && b->cookie == r.cookie &&
                b->incarnation == r.incarnation) {
                if (b->offer)
                    (void)finish(*b, true, run);
                erase(*b);
            }
            // An attach may have failed before publication: absence proves no pointers.
        }
        return true;
    }

    uint64_t next_deadline() const {
        uint64_t result = UINT64_MAX;
        for (const auto* b = first_; b; b = b->next)
            if (b->offer && b->expires < result)
                result = b->expires;
        return result;
    }

    /** At most one batch per binding per turn. Malformed peers can poison only
     * their own binding; they cannot force unbounded work or select another socket. */
    template <class Run, class Clock, class Publish>
    bool poll(Clock clock, Run& run, Publish publish, unsigned maximum = 512,
              bool* wake_waiters = nullptr) {
        bool progress = false;
        unsigned serviced = 0;
        if (!first_)
            return false;
        auto* slot = poll_cursor_ ? poll_cursor_ : first_;
        const auto size = bindings_.count();
        for (size_t scanned = 0; scanned < size; ++scanned) {
            auto& b = *slot;
            slot = b.next ? b.next : first_;
            if (b.offer && clock() >= b.expires) {
                (void)finish(b, true, run);
                publish(message_);
                b.poisoned = true;
            }
            auto* control = reinterpret_cast<const tunix_service_control_page*>(b.mapping.control);
            if (serviced >= maximum || b.poisoned ||
                !__atomic_load_n(&control->open, __ATOMIC_ACQUIRE))
                continue;
            auto* request = reinterpret_cast<const Request*>(b.mapping.request);
            const auto sequence = __atomic_load_n(&request->sequence, __ATOMIC_ACQUIRE);
            auto* response = reinterpret_cast<Response*>(b.mapping.response);
            const auto completed = __atomic_load_n(&response->sequence, __ATOMIC_RELAXED);
            if (sequence == completed)
                continue;
            memcpy(static_cast<void*>(&snapshot_), request, offsetof(Request, data));
            snapshot_.peer6 = request->peer6;
            if (snapshot_.operation == Operation::send && snapshot_.size <= capacity)
                memcpy(snapshot_.data, request->data, snapshot_.size);
            // A lane is shared only within an exact application/provider group.
            // Identity selects a previously admitted membership of THIS lane;
            // it can never select an arbitrary endpoint or another process.
            if (snapshot_.identity != b.mapping.identity)
                continue;
            if (!sequence || completed == UINT32_MAX || sequence != completed + 1 ||
                snapshot_.sequence != sequence ||
                __atomic_load_n(&request->sequence, __ATOMIC_ACQUIRE) != sequence) {
                b.poisoned = true;
                continue;
            }
            reset_message();
            execute(b, clock, run);
            // Only the final owner state is needed for this ordered batch.
            // Coalesce readiness publication rather than trapping per chunk.
            publish(message_);
            response_.identity = b.mapping.identity;
            memcpy(reinterpret_cast<uint8_t*>(response) + sizeof(uint32_t),
                   reinterpret_cast<const uint8_t*>(&response_) + sizeof(uint32_t),
                   offsetof(Response, data) - sizeof(uint32_t) + response_.size);
            response->datagram6 = response_.datagram6;
            __atomic_store_n(&response->sequence, sequence, __ATOMIC_RELEASE);
            if (wake_waiters && !*wake_waiters) {
                // Order the published response before inspecting kernel waiters.
                // A later waiter will observe the sequence before it can sleep.
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                *wake_waiters = __atomic_load_n(&control->waiter, __ATOMIC_ACQUIRE) != 0;
            }
            progress = true;
            ++serviced;
            poll_cursor_ = slot;
        }
        return progress;
    }
};
}

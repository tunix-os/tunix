// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "control_packet.hpp"
#include "poll_array.hpp"
#include "render_contract.hpp"
#include <tunix/capability.h>
#include <tunix/ipc.h>
#include <tunix/service.h>
#include <tunix/service_peer.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

namespace tunix::render {
/** Per-connection state. Derive Client from Channel and keep it trivially
 * copyable. The poll owner moves these records. Asynchronous jobs must point
 * to separately owned storage retired by Backend::disconnect. */
template <class ContextId> struct Channel {
    ContextId context;
    uint64_t sequence;
    void* lane;
    size_t bytes; ///< Usable bytes. Backend may reserve a suffix for status.
};

/** A single admission can transfer one leaf and/or register its lifetime watch.
 * A watch stays registered even on failed delivery. The backend owns the
 * watch FD and closes it in retire(allocation) after the last leaf is gone. */
struct Reply {
    tunix_render_completion done;
    int fd = -1, watch = -1;
    uint64_t allocation{};
    bool lost{}; ///< Report the error if possible, then retire just this context.
};

namespace detail {
namespace packets = ::service::control;

/** One poll owner for each listening endpoint. Slots are either clients or
 * allocation watches. The provider incarnation never changes over this loop. */
template <class Backend> class Server {
    using Client = typename Backend::Client;
    using Context = decltype(Client::context);
    static_assert(__is_trivially_copyable(Client));
    static_assert(Context(-1) > 0 && sizeof(Context) <= sizeof(uint64_t));

    struct Slot {
        Client client;
        uint64_t allocation, mapped_bytes;
        int reservation, lane_charge;
        tunix_render_provider pending;
        size_t length;
        int reply_fd;
    };

    Backend& backend_;
    const int operating_;
    const uint64_t provider_;
    const Capabilities caps_;
    Context issued_;
    packets::PollArray sockets_;
    Slot* slots_{};
    size_t capacity_{}, count_{1};

    // Reserve a slot before handing an operation to the backend. In particular,
    // never materialize an allocation for which we cannot monitor retirement.
    bool reserve() {
        if (count_ == SIZE_MAX || !sockets_.reserve(count_ + 1))
            return false;
        if (capacity_ >= sockets_.capacity)
            return true;
        if (sockets_.capacity > SIZE_MAX / sizeof(Slot))
            return false;
        auto* next = static_cast<Slot*>(realloc(slots_, sockets_.capacity * sizeof(Slot)));
        if (!next)
            return false;
        slots_ = next;
        capacity_ = sockets_.capacity;
        return true;
    }

    bool enroll(int fd) {
        tunix_service_peer peer{};
        socklen_t size = sizeof(peer);
        if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &size) ||
            size != sizeof(peer) || peer.role || peer.flags != TUNIX_SERVICE_PEER_RENDER ||
            !peer.incarnation || !peer.image || peer.provider != provider_ ||
            issued_ == Context(-1) || !reserve())
            return false;
        uint64_t charge;
        if (__builtin_add_overflow(sizeof(Slot) + sizeof(pollfd), backend_.context_bytes(),
                                   &charge))
            return false;
        Slot& slot = slots_[count_];
        slot = {};
        slot.reservation = ioctl(operating_, TU_RENDER_RESERVE, &charge);
        if (slot.reservation < 0)
            return false;

        slot.client.context = ++issued_;
        if (!backend_.open(slot.client)) {
            close(slot.reservation);
            return false;
        }
        // Install before delivery so even a failed handshake follows normal
        // backend retirement. The caller removes it on a failed send.
        sockets_.data[count_++] = {fd, POLLIN, 0};
        return true;
    }

    int map_lane(Slot& slot, uint64_t bytes, Reply& reply) {
        if (!(caps_.flags & TU_RENDER_SHARED_LANE))
            return ENOTSUP;
        if (!bytes || bytes > PTRDIFF_MAX || bytes % getpagesize())
            return EINVAL;
        if (slot.mapped_bytes)
            return EBUSY;
        const int charge = ioctl(operating_, TU_RENDER_RESERVE, &bytes);
        if (charge < 0)
            return errno;
        // The mapping is the driver's only access. Limit the descriptor before
        // publication. Dispatch always disposes of an unsent reply descriptor.
        reply.fd = tunix_shm_create(bytes, O_CLOEXEC);
        if (reply.fd >= 0) {
            void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, reply.fd, 0);
            if (p != MAP_FAILED) {
                if (!tunix_fd_rights_limit(reply.fd, TU_RIGHT_STAT | TU_RIGHT_TRANSFER |
                                                         TU_RIGHT_MAP_READ | TU_RIGHT_MAP_WRITE)) {
                    slot.lane_charge = charge;
                    slot.client.lane = p;
                    slot.client.bytes = slot.mapped_bytes = bytes;
                    reply.done.name = backend_.batch_limit();
                    return 0;
                }
                const int error = errno;
                munmap(p, bytes);
                errno = error;
            }
        }
        const int error = errno;
        close(charge);
        return error;
    }

    // A slow reader retains exactly one completion. Never replay a submitted
    // operation when retrying sendmsg or hold a hardware lock over the retry.
    bool flush(size_t i) {
        auto& slot = slots_[i];
        auto& socket = sockets_.data[i];
        const auto n = packets::send(socket.fd, &slot.pending, slot.length, slot.reply_fd);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            socket.events = POLLOUT;
            return true;
        }
        if (slot.reply_fd >= 0)
            close(slot.reply_fd);
        const bool ok = n == ssize_t(slot.length);
        slot.length = 0;
        socket.events = POLLIN;
        return ok;
    }

    enum class Step { Next, Drop, Fatal };

    Step dispatch(size_t i) {
        if (sockets_.data[i].revents != sockets_.data[i].events)
            return Step::Drop;
        if (slots_[i].length)
            return flush(i) ? Step::Next : Step::Drop;

        const bool room = reserve(); // may move both arrays
        auto& slot = slots_[i];
        auto& client = slot.client;
        const int fd = sockets_.data[i].fd;
        tunix_render_request request{};
        packets::Attachments<1> received;
        const auto n = packets::receive(fd, &request, sizeof(request), received);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            return Step::Next;
        // UINT64_MAX is reserved for the lost status sentinel.
        if (n != sizeof(request) || request.sequence == UINT64_MAX ||
            request.sequence != client.sequence + 1)
            return Step::Drop;
        client.sequence = request.sequence;
        Reply reply{{client.sequence, EINVAL, 0}};
        slot.length = sizeof(reply.done);
        if (!request.reserved) {
            if (request.operation == TU_RENDER_IDENTIFY) {
                if (!received.count) {
                    reply.done.error =
                        caps_.identify(request, provider_, client.context, slot.pending);
                    if (!reply.done.error)
                        slot.length = sizeof(slot.pending);
                }
            } else if (request.operation == TU_RENDER_LANE) {
                if (!received.count)
                    reply.done.error = map_lane(slot, request.arguments.lane.bytes, reply);
            } else if (!backend_.submit(client, fd, request, received.descriptors[0], room,
                                        reply)) {
                return Step::Fatal;
            }
        }
        if (reply.watch >= 0) {
            if (!room || !reply.allocation)
                return Step::Fatal;
            slots_[count_] = {};
            slots_[count_].allocation = reply.allocation;
            sockets_.data[count_++] = {reply.watch, POLLIN, 0};
        }
        if (reply.done.error && reply.fd >= 0) {
            close(reply.fd);
            reply.fd = -1;
        }
        slot.pending.result = reply.done;
        slot.reply_fd = reply.fd;
        return flush(i) && !reply.lost ? Step::Next : Step::Drop;
    }

    bool remove(size_t i) {
        auto& slot = slots_[i];
        if (slot.allocation) {
            backend_.retire(slot.allocation);
        } else {
            const int fd = sockets_.data[i].fd;
            if (slot.length && slot.reply_fd >= 0)
                close(slot.reply_fd);
            // In-flight hardware may still publish to the status page.
            if (!backend_.disconnect(slot.client, fd))
                return false;
            if (slot.mapped_bytes) {
                munmap(slot.client.lane, slot.mapped_bytes);
                close(slot.lane_charge);
            }
            close(slot.reservation);
            close(fd);
        }
        --count_;
        slots_[i] = slots_[count_];
        sockets_.data[i] = sockets_.data[count_];
        return true;
    }

public:
    Server(Backend& backend, int operating, uint64_t provider, Context issued)
        : backend_(backend), operating_(operating), provider_(provider),
          caps_(backend.capabilities()), issued_(issued) {}

    bool run(int listener) {
        sockets_.data[0] = {listener, POLLIN, 0};
        for (;;) {
            if (poll(sockets_.data, count_, -1) < 0) {
                if (errno == EINTR)
                    continue;
                return false;
            }
            for (size_t i = count_; i-- > 1;) {
                if (!sockets_.data[i].revents)
                    continue;
                const auto step = slots_[i].allocation ? Step::Drop : dispatch(i);
                if (step == Step::Fatal || (step == Step::Drop && !remove(i)))
                    return false;
            }
            if (!sockets_.data[0].revents)
                continue;
            if (sockets_.data[0].revents != POLLIN)
                return false;
            const int fd = tunix_service_accept(listener, SOCK_NONBLOCK);
            if (fd < 0) {
                if (errno == EINTR || errno == EAGAIN)
                    continue;
                return false;
            }
            if (!enroll(fd)) {
                close(fd);
                continue;
            }
            const tunix_render_opened opened{provider_, issued_};
            if (packets::send(fd, &opened, sizeof(opened)) != sizeof(opened) && !remove(count_ - 1))
                return false;
        }
    }
};
}

/** Run one render endpoint in thread context. Pass the operating grant FD,
 * nonblocking listener, authenticated incarnation and last reserved context.
 * Backend owns device commands. open rolls back on refusal. submit borrows its
 * input FD, accepts one request and places ordinary errors in Reply. Returning
 * false from submit or disconnect requires immediate whole-grant retirement.
 * The loop returns only on such a fatal error or loss of the listener. */
template <class Backend>
bool serve(Backend& backend, int operating, int listener, uint64_t provider,
           decltype(Backend::Client::context) issued = 0) {
    return detail::Server<Backend>(backend, operating, provider, issued).run(listener);
}
}

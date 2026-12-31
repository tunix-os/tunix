// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "control_packet.hpp"
#include "poll_array.hpp"
#include "render_queue.hpp"
#include "render_contract.hpp"
#include <tunix/capability.h>
#include <tunix/event.h>
#include <tunix/event_deadline.h>
#include <tunix/ipc.h>
#include <tunix/service.h>
#include <tunix/service_peer.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>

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
 * A watch stays registered even on failed delivery. After the last leaf
 * closes, retire(allocation) takes the watch back. The backend must close
 * it or keep its full reservation until a successful image reissue. */
struct Reply {
    tunix_render_completion done;
    int fd = -1, watch = -1;
    uint64_t allocation{};
    bool lost{}; ///< Report the error if possible, then retire just this context.
    bool queued{}; ///< This request may have dependent work already in the SQ.
};

namespace detail {
namespace packets = ::service::control;

/** One dispatcher owns the endpoint and its event set. A token names a slot,
 * never an address into the movable array. Only dispatching a slot's own event
 * removes it. Each wait returns a given registration at most once. */
template <class Backend> class Server {
    using Client = typename Backend::Client;
    using Context = decltype(Client::context);
    static_assert(__is_trivially_copyable(Client));
    static_assert(Context(-1) > 0 && sizeof(Context) <= sizeof(uint64_t));

    struct Slot {
        SubmissionQueue submissions;
        Client client;
        uint64_t allocation, mapped_bytes;
        int reservation, lane_charge;
        tunix_render_provider pending;
        size_t length;
        int reply_fd;
        size_t next_free;
    };

    Backend& backend_;
    const int operating_;
    const uint64_t provider_;
    const Capabilities caps_;
    Context issued_;
    packets::PollArray sockets_;
    Slot* slots_{};
    size_t capacity_{}, count_{1}, free_{};
    int events_{-1};

    static uint64_t monotonic_ns() {
        timespec now{};
        if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
            return UINT64_MAX;
        return uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
    }

    // Allocation failures are safe to retry before publication. Allow
    // backends with a cache to surrender idle reservations at admission too.
    bool reclaim(int error) {
        if constexpr (requires { backend_.reclaim(error); })
            return backend_.reclaim(error);
        return false;
    }

    int charge(uint64_t bytes) {
        const int fd = ioctl(operating_, TU_RENDER_RESERVE, &bytes);
        return fd < 0 && reclaim(errno) ? ioctl(operating_, TU_RENDER_RESERVE, &bytes) : fd;
    }

    // Closing a descriptor unregisters it. A backend may keep a watch after
    // HUP for reissue, so use one-shot and rearm it with the new token.
    // Keep the poll array valid even if the kernel cannot fund a new event
    // subscription. An image may already have been submitted at this point.
    void subscribe(size_t i, bool modify = false) {
        if (events_ < 0)
            return;
        const auto& socket = sockets_.data[i];
        const bool watch = i && slots_[i].allocation;
        const tunix_ready_event event{unsigned(socket.events) | (watch ? TUNIX_EVENT_ONESHOT : 0),
                                      0, i};
        if ((modify || watch) &&
            !tunix_event_set_control(events_, TUNIX_EVENT_MODIFY, socket.fd, &event))
            return;
        if (!tunix_event_set_control(events_, TUNIX_EVENT_ADD, socket.fd, &event))
            return;
        close(events_);
        events_ = -1;
    }

    size_t insert(int fd, const Slot& slot) {
        const auto i = free_ ? free_ : count_++;
        if (free_)
            free_ = slots_[i].next_free;
        slots_[i] = slot;
        sockets_.data[i] = {fd, POLLIN, 0};
        subscribe(i);
        return i;
    }

    // Reserve a slot before handing an operation to the backend. In particular,
    // never materialize an allocation for which we cannot monitor retirement.
    bool reserve() {
        if (free_)
            return true;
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

    size_t enroll(int fd) {
        tunix_service_peer peer{};
        socklen_t size = sizeof(peer);
        if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &size) ||
            size != sizeof(peer) || peer.role || peer.flags != TUNIX_SERVICE_PEER_RENDER ||
            !peer.incarnation || !peer.image || peer.provider != provider_ ||
            issued_ == Context(-1) || !reserve())
            return 0;
        uint64_t bytes;
        if (__builtin_add_overflow(sizeof(Slot) + sizeof(pollfd), backend_.context_bytes(), &bytes))
            return 0;
        Slot slot{};
        slot.reservation = charge(bytes);
        if (slot.reservation < 0)
            return 0;

        slot.client.context = ++issued_;
        if (!backend_.open(slot.client)) {
            close(slot.reservation);
            return 0;
        }
        // Install before delivery so even a failed handshake follows normal
        // backend retirement. The caller removes it on a failed send.
        return insert(fd, slot);
    }

    int map_lane(Slot& slot, uint64_t bytes, Reply& reply) {
        if (!(caps_.flags & TU_RENDER_SHARED_LANE))
            return ENOTSUP;
        if (!bytes || bytes > PTRDIFF_MAX || bytes % getpagesize())
            return EINVAL;
        if (slot.mapped_bytes)
            return EBUSY;
        const int reservation = charge(bytes);
        if (reservation < 0)
            return errno;
        // The mapping is the driver's only access. Limit the descriptor before
        // publication. Dispatch always disposes of an unsent reply descriptor.
        reply.fd = tunix_shm_create(bytes, O_CLOEXEC);
        if (reply.fd < 0 && reclaim(errno))
            reply.fd = tunix_shm_create(bytes, O_CLOEXEC);
        if (reply.fd >= 0) {
            void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, reply.fd, 0);
            if (p != MAP_FAILED) {
                if (!tunix_fd_rights_limit(reply.fd, TU_RIGHT_STAT | TU_RIGHT_TRANSFER |
                                                         TU_RIGHT_MAP_READ | TU_RIGHT_MAP_WRITE)) {
                    slot.lane_charge = reservation;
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
        close(reservation);
        return error;
    }

    // A slow reader retains exactly one completion. Never replay a submitted
    // operation when retrying sendmsg or hold a hardware lock over the retry.
    bool flush(size_t i) {
        auto& slot = slots_[i];
        auto& socket = sockets_.data[i];
        const auto n = packets::send(socket.fd, &slot.pending, slot.length, slot.reply_fd);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            if (socket.events != POLLOUT) {
                socket.events = POLLOUT;
                subscribe(i, true);
            }
            return true;
        }
        if (slot.reply_fd >= 0)
            close(slot.reply_fd);
        const bool ok = n == ssize_t(slot.length);
        slot.length = 0;
        const short wanted = POLLIN | (slot.submissions.attached() ? POLLPRI : 0);
        if (socket.events != wanted) {
            socket.events = wanted;
            subscribe(i, true);
        }
        return ok;
    }

    enum class Step { Next, Drop, Fatal };

    // Give each ready context a turn. The quantum bounds latency for
    // unrelated work and is independent of the funded queue capacity.
    static constexpr unsigned quantum = 4;

    Step drain(size_t i, unsigned& remaining) {
        auto& slot = slots_[i];
        auto& submissions = slot.submissions;
        auto& client = slot.client;
        if (!ring::active(submissions.queue)) {
            // A shared-address-space transition can withdraw direct access
            // while leaving the ordinary connection usable.
            if (!ring::release(submissions.queue))
                return Step::Drop;
            sockets_.data[i].events = POLLIN;
            subscribe(i, true);
            return Step::Next;
        }
        uint64_t available;
        if (!submissions.available(available))
            return Step::Drop;
        for (unsigned j = 0; remaining && j < available; ++j, --remaining) {
            tunix_render_request request;
            submissions.read(request);
            if (request.sequence == UINT64_MAX || request.sequence != client.sequence + 1 ||
                !ring::active(submissions.queue))
                return Step::Drop;
            client.sequence = request.sequence;
            Reply reply{{client.sequence, EINVAL, 0}};
            reply.queued = true;
            if constexpr (requires { backend_.queueable(request); }) {
                if (!request.reserved && backend_.queueable(request) &&
                    !backend_.submit(client, sockets_.data[i].fd, request, -1, false, reply))
                    return Step::Fatal;
            }
            // An incorrect backend contract cannot silently lose a
            // capability or a retirement watch through a memory record.
            if (reply.watch >= 0 || reply.fd >= 0)
                return Step::Fatal;
            if (reply.lost)
                return Step::Drop;
            submissions.record(reply.done);
        }
        return !available || submissions.publish() ? Step::Next : Step::Drop;
    }

    Step dispatch(size_t i) {
        const auto events = sockets_.data[i].revents;
        if (!events || (events & ~sockets_.data[i].events))
            return Step::Drop;
        if (slots_[i].length)
            return flush(i) ? Step::Next : Step::Drop;
        if (events & POLLPRI) {
            unsigned budget = quantum;
            const auto step = drain(i, budget);
            if (step != Step::Next || !(events & POLLIN))
                return step;
        }
        // Control is only legal after the last queued completion was
        // consumed. Do not let a packet overtake a queued mutation.
        auto& submissions = slots_[i].submissions;
        if (submissions.attached() && !submissions.drained())
            return Step::Drop;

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
            } else if (request.operation == TU_RENDER_OPEN_QUEUE ||
                       request.operation == TU_RENDER_CLOSE_QUEUE) {
                const uint64_t offer = request.arguments.queue.offer;
                if (!received.count && (caps_.flags & TU_RENDER_QUEUES))
                    reply.done.error = request.operation == TU_RENDER_OPEN_QUEUE
                                           ? slot.submissions.open(fd, offer)
                                           : slot.submissions.close(offer);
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
            Slot watch{};
            watch.allocation = reply.allocation;
            insert(reply.watch, watch);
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
        sockets_.data[i] = {-1, 0, 0};
        slots_[i].next_free = free_;
        free_ = i;
        return true;
    }

    bool process(size_t i) {
        const auto step = slots_[i].allocation ? Step::Drop : dispatch(i);
        return step == Step::Next || (step == Step::Drop && remove(i));
    }

    // The event set has already placed each selected level-triggered watch
    // at its ready tail. Keep only those active indices for one bounded turn.
    // A client may refill after consuming its first CQ response while we are
    // handling a neighbour. No scan of idle queues and no wait for new work.
    struct Turn {
        size_t index;
        unsigned remaining;
    };

    bool serve(Turn& turn) {
        const auto i = turn.index;
        const auto step = drain(i, turn.remaining);
        if (step == Step::Next && slots_[i].submissions.attached())
            return true;
        turn.index = 0;
        return step == Step::Next || (step == Step::Drop && remove(i));
    }

    template <size_t N>
    bool dispatch_ready(tunix_ready_event (&ready)[N], int count, uint64_t deadline) {
        Turn active[N];
        unsigned used = 0;
        sockets_.data[0].revents = 0;
        for (int j = 0; j < count; ++j) {
            const size_t i = ready[j].token;
            auto& socket = sockets_.data[i];
            socket.revents = short(ready[j].events);
            if (!i)
                continue;
            if (count > 1 && socket.revents == POLLPRI && (socket.events & POLLPRI)) {
                ring::disarm(slots_[i].submissions.queue);
                active[used] = {i, quantum};
                if (!serve(active[used++]))
                    return false;
            } else if (!process(i)) {
                return false;
            }
        }

        // Socket control, inactive clients and fence progress get another
        // turn after at most one quantum per selected context. Never spin
        // if all producers are waiting, sleeping or out of CQ credits.
        bool progress = used > 1;
        while (progress && (deadline == UINT64_MAX || monotonic_ns() < deadline)) {
            progress = false;
            for (unsigned j = 0; j < used; ++j) {
                auto& turn = active[j];
                if (!turn.index || !turn.remaining)
                    continue;
                const auto before = turn.remaining;
                if (!serve(turn))
                    return false;
                progress |= turn.remaining != before;
            }
        }
        // Level-triggered collection rechecks these tails after the arms,
        // including when a client published while notifications were off.
        for (unsigned j = 0; j < used; ++j)
            if (active[j].index)
                ring::arm(slots_[active[j].index].submissions.queue);
        return true;
    }

public:
    Server(Backend& backend, int operating, uint64_t provider, Context issued)
        : backend_(backend), operating_(operating), provider_(provider),
          caps_(backend.capabilities()), issued_(issued) {}

    bool run(int listener) {
        constexpr bool timed_progress = requires { backend_.service_deadline(); };
        sockets_.data[0] = {listener, POLLIN, 0};
        events_ = tunix_event_set_create(O_CLOEXEC);
        subscribe(0);
        uint64_t accept_after = UINT64_MAX;
        for (;;) {
            int retry_ms = -1;
            if (accept_after != UINT64_MAX) {
                const auto now = monotonic_ns();
                if (now == UINT64_MAX)
                    return false;
                if (now >= accept_after) {
                    accept_after = UINT64_MAX;
                    sockets_.data[0].events = POLLIN;
                    subscribe(0, true);
                } else if constexpr (!timed_progress) {
                    retry_ms = int((accept_after - now + 999999) / 1000000);
                }
            }
            // Check due work between ready batches too. A busy client
            // must not postpone hardware progress or listener backoff.
            auto deadline = accept_after;
            if constexpr (timed_progress) {
                const auto progress = backend_.service_deadline();
                if (progress < deadline)
                    deadline = progress;
            }
            if (events_ >= 0) {
                // Match the kernel's inline result batch. More ready entries
                // stay queued in FIFO order, independently of client count.
                tunix_ready_event ready[16];
                constexpr int count = sizeof(ready) / sizeof(ready[0]);
                // A synchronous backend only times listener backoff. Keep
                // its static link independent of the optional deadline API.
                const int n =
                    timed_progress
                        ? tunix_event_set_wait_until(events_, ready, count, deadline, nullptr)
                        : tunix_event_set_wait(events_, ready, count, retry_ms, nullptr);
                if (n < 0) {
                    if (errno == EINTR)
                        continue;
                    return false;
                }
                if constexpr (requires { backend_.dispatch_batch(unsigned{}); }) {
                    unsigned active = 0;
                    for (int j = 0; j < n; ++j)
                        if (ready[j].token && !slots_[ready[j].token].allocation &&
                            (ready[j].events & (POLLIN | POLLPRI)))
                            ++active;
                    backend_.dispatch_batch(active);
                }
                if (!dispatch_ready(ready, n, deadline))
                    return false;
            } else {
                timespec delay{};
                if (deadline != UINT64_MAX) {
                    const auto now = monotonic_ns();
                    if (now == UINT64_MAX)
                        return false;
                    const auto ns = deadline > now ? deadline - now : 0;
                    delay.tv_sec = ns / 1000000000;
                    delay.tv_nsec = ns % 1000000000;
                }
                if (ppoll(sockets_.data, count_, deadline == UINT64_MAX ? nullptr : &delay,
                          nullptr) < 0) {
                    if (errno == EINTR)
                        continue;
                    return false;
                }
                if constexpr (requires { backend_.dispatch_batch(unsigned{}); })
                    backend_.dispatch_batch(1);
                for (size_t i = count_; i-- > 1;)
                    if (sockets_.data[i].revents && !process(i))
                        return false;
            }
            if (!sockets_.data[0].revents)
                continue;
            if (sockets_.data[0].revents != POLLIN)
                return false;
            const int fd = tunix_service_accept(listener, SOCK_NONBLOCK);
            if (fd < 0) {
                const int error = errno;
                if (error == EINTR || error == EAGAIN || reclaim(error))
                    continue;
                if (error == EMFILE || error == ENFILE || error == ENOMEM) {
                    // The unaccepted endpoint is still queued. Suppress
                    // listener readiness while existing clients retire.
                    const auto now = monotonic_ns();
                    if (now >= UINT64_MAX - packets::admission_retry_ns)
                        return false;
                    accept_after = now + packets::admission_retry_ns;
                    sockets_.data[0].events = 0;
                    subscribe(0, true);
                    continue;
                }
                return false;
            }
            const auto i = enroll(fd);
            if (!i) {
                close(fd);
                continue;
            }
            const tunix_render_opened opened{provider_, issued_};
            if (packets::send(fd, &opened, sizeof(opened)) != sizeof(opened) && !remove(i))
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
 * Advertising TU_RENDER_QUEUES requires queueable(request) to opt in
 * only operations which never accept or produce FDs or change watches.
 * dispatch_batch(active) optionally hints at the current ready context count.
 * Optional service_deadline() services due work and returns the next absolute
 * monotonic deadline in ns or UINT64_MAX when no timed work remains.
 * The loop returns only on such a fatal error or loss of the listener. */
template <class Backend>
bool serve(Backend& backend, int operating, int listener, uint64_t provider,
           decltype(Backend::Client::context) issued = 0) {
    return detail::Server<Backend>(backend, operating, provider, issued).run(listener);
}
}

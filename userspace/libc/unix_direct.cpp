// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "socket_direct.hpp"
#include "wait_event.hpp"
#include <tunix/checked_copy.h>
#include <tunix/internal/unix_direct.hpp>
#include <tunix/service_io.h>
#include <errno.h>

namespace tunix::dispatch {
namespace {
namespace wire = tunix::local;

auto& view(void* control) {
    return *static_cast<const wire::View*>(control);
}

void control(unsigned op, uint64_t id, unsigned bytes = 0) {
    tunix_service_binding request{
        1, sizeof(tunix_service_binding), TU_INTERFACE_UNIX, 0, -1, 0, id, 0, bytes, 0};
    tunix_service_binding_control(op, &request);
}

// All pointers come from this caller or its read-only view. A concurrent
// withdraw can replace VAs by inert pages, never point them into a new link.
struct Vectors {
    iovec local[16];
    unsigned index = 0;
    size_t within = 0;

    bool move(uintptr_t address, unsigned count, bool send) {
        while (count) {
            auto& v = local[index];
            const size_t left = v.iov_len - within;
            const unsigned bytes = left < count ? unsigned(left) : count;
            if (bytes) {
                if (UINTPTR_MAX - within < uintptr_t(v.iov_base))
                    return false;
                auto* user = reinterpret_cast<void*>(uintptr_t(v.iov_base) + within);
                auto* shared = reinterpret_cast<void*>(address);
                if (tunix_copy_checked(send ? shared : user, send ? user : shared, bytes))
                    return false;
                count -= bytes;
                address += bytes;
                within += bytes;
            }
            if (within == v.iov_len) {
                ++index;
                within = 0;
            }
        }
        return true;
    }
};

// Bridge a short handoff while the producer is running. Monitored waits
// use a qualified hardware timer. A stopped or uncooperative peer cannot
// delay the normal wait queue beyond this budget. Poll holds no cursor
// claim so it only waits once on a publication already in progress.
inline uint64_t incoming(const wire::Progress& remote, uint64_t head,
                         const wire::Interest* end = nullptr, wire::Cursor* mine = nullptr) {
    const auto& cursor = remote.produced;
    auto tail = wire::load(cursor.position);
    if ((tail & (wire::stop | wire::valid)) != wire::valid || wire::distance(head, tail) ||
        (end && wire::load(end->nonblocking)))
        return tail;
    // Each qualified attempt is at most 500 ns of requested hardware wait.
    // After the initial budget only extend a transfer already in progress.
    constexpr unsigned handoff = 12;
    // A peer may still be consuming our request before publishing its
    // reply. A claim in either direction is a hint, never a reason to
    // wait indefinitely. Poll only samples an active writer once.
    const auto engaged = [&] {
        return (tail & wire::busy) || (wire::load(remote.consumed.position) & wire::busy);
    };
    if (!mine && !(tail & wire::busy))
        return tail;
    if (mine && mine->skip && !engaged()) {
        --mine->skip;
        return tail;
    }
    const auto attempts = mine ? 2 * handoff : 1;
    for (unsigned i = 0; i < attempts; ++i) {
        if (i >= handoff && !engaged())
            break;
        if (!sync::wait_publication(&cursor.position, tail))
            break;
        tail = wire::load(cursor.position);
        if ((tail & (wire::stop | wire::valid)) != wire::valid)
            return tail;
        if (wire::distance(head, tail)) {
            if (mine)
                mine->interval = mine->skip = 0;
            return tail;
        }
    }
    if (mine) {
        // Failed probes cost CPU time when runnable work outnumbers cores.
        // Probe again after 1, 3, 7, 15 and finally 31 empty blocking reads.
        mine->interval = mine->interval >= 15 ? 31 : 2 * mine->interval + 1;
        mine->skip = mine->interval;
    }
    return tail;
}

void grow(const wire::View& v, wire::Cursor& cursor, const wire::Cursor& peer, uint32_t limit,
          uint64_t id, size_t bytes) {
    const auto capacity = wire::load(v.transmit.capacity);
    if (capacity >= limit)
        return;
    const auto count = bytes < limit ? unsigned(bytes) : limit;
    const auto pending = wire::load(cursor.demand);
    const auto used = wire::distance(wire::load(peer.position), wire::load(cursor.position));
    if (used) {
        if (used <= capacity && count > capacity - used) {
            const auto target = used + count < limit ? unsigned(used + count) : limit;
            if (pending < target)
                __atomic_store_n(&cursor.demand, target, __ATOMIC_RELAXED);
        }
        return;
    }
    if (pending > capacity || count > capacity) {
        __atomic_store_n(&cursor.demand, 0u, __ATOMIC_RELAXED);
        control(TU_BINDING_TRANSMIT_WINDOW, id, pending > count ? pending : count);
    }
}

Result scalar(void* binding, void* data, size_t bytes, bool sending) {
    iovec vector{data, bytes};
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    return local_message(binding, &message, 0, sending);
}
} // namespace

const Adapter local_adapter{
    TU_INTERFACE_UNIX, nullptr, [](void* p) { return wire::load(view(p).open) != 0; },
    [](void* p, void* data, size_t bytes) { return scalar(p, data, bytes, false); },
    [](void* p, const void* data, size_t bytes) {
        return scalar(p, const_cast<void*>(data), bytes, true);
    }};

Result local_poll(pollfd* descriptor, bool immediate, bool infinite) {
    pollfd p;
    if (tunix_copy_checked(&p, descriptor, sizeof(p)))
        return Result::completed(-EFAULT);
    const auto cached = cached_binding(p.fd);
    if (cached.adapter != &local_adapter)
        return {};
    const auto& v = view(cached.control);
    if (!wire::load(v.active) || !wire::load(v.can_poll))
        return {};
    const auto side = wire::load(v.side);
    auto* local = reinterpret_cast<const wire::Progress*>(wire::load(v.local));
    auto* remote = reinterpret_cast<const wire::Progress*>(wire::load(v.remote));
    auto* signal = reinterpret_cast<const wire::Signals*>(wire::load(v.signals));
    if (!local || !remote || !signal)
        return {};

    const auto head = wire::load(local->consumed.position);
    auto in = wire::distance(head, !immediate && p.events == POLLIN
                                       ? incoming(*remote, head)
                                       : wire::load(remote->produced.position));
    if (infinite && p.events == POLLIN && !in && !wire::load(signal->end[side].sealed) &&
        !wire::load(signal->end[1 - side].sealed)) {
        // Arm a single reader before the kernel's final predicate check.
        // No temporary poll set, local cursor claim or userspace pointer
        // survives the sleep. This is a hint, never a reservation.
        const auto status = local_notify(TU_BINDING_POLL_READ, wire::load(v.identity));
        if (status == -EINTR || status == -ECANCELED)
            return Result::completed(status);
        if (!wire::load(v.open)) {
            p.revents = POLLNVAL;
            return Result::completed(tunix_copy_checked(descriptor, &p, sizeof(p)) ? -EFAULT : 1);
        }
        if (status)
            return {};
        in = wire::distance(wire::load(local->consumed.position),
                            wire::load(remote->produced.position));
    }
    const auto out =
        wire::distance(wire::load(remote->consumed.position), wire::load(local->produced.position));
    // A seal can imply a mediated tail, a half-close or an error. Recheck
    // after observing the cursors. Only an entirely direct state is final.
    if (in > wire::load(v.receive.capacity) || out > wire::load(v.transmit.capacity) ||
        wire::load(signal->end[side].sealed) || wire::load(signal->end[1 - side].sealed) ||
        !wire::load(v.active))
        return {};
    p.revents = 0;
    if (in)
        p.revents |= p.events & POLLIN;
    if (out < wire::load(signal->end[side].limit))
        p.revents |= p.events & POLLOUT;
    if (!immediate && !p.revents)
        return {}; // The kernel arms a waiter and checks again before sleeping.
    if (tunix_copy_checked(descriptor, &p, sizeof(p)))
        return Result::completed(-EFAULT);
    return Result::completed(p.revents != 0);
}

Result local_message(void* binding, msghdr* header, unsigned flags, bool sending) {
    const auto& v = view(binding);
    if (!wire::load(v.active) ||
        (flags & ~(MSG_DONTWAIT | (sending ? MSG_NOSIGNAL : MSG_PEEK | MSG_CMSG_CLOEXEC))))
        return {};

    msghdr h;
    if (tunix_copy_checked(&h, header, sizeof(h)))
        return Result::completed(-EFAULT);
    Vectors vectors;
    // Longer vectors and ancillary sends take the kernel's full scatter/gather
    // path. Receiving with control space is common even without an fd.
    if (!h.msg_iovlen || h.msg_iovlen > sizeof(vectors.local) / sizeof(iovec) ||
        (sending && (h.msg_name || h.msg_namelen)) ||
        (h.msg_controllen && (sending || !wire::load(v.can_transfer))))
        return {};
    if (tunix_copy_checked(vectors.local, h.msg_iov, h.msg_iovlen * sizeof(iovec)))
        return Result::completed(-EFAULT);
    size_t bytes = 0;
    for (unsigned i = 0; i < h.msg_iovlen; ++i) {
        if (vectors.local[i].iov_len > INT64_MAX - bytes)
            return {};
        bytes += vectors.local[i].iov_len;
    }
    if (!bytes)
        return {};

    const auto id = wire::load(v.identity);
    const auto side = wire::load(v.side);
    auto* local = reinterpret_cast<wire::Progress*>(wire::load(v.local));
    auto* remote = reinterpret_cast<const wire::Progress*>(wire::load(v.remote));
    auto* signal = reinterpret_cast<const wire::Signals*>(wire::load(v.signals));
    if (!local || !remote || !signal || !wire::load(v.open))
        return {};
    auto& mine = sending ? local->produced : local->consumed;
    const auto& peer = sending ? remote->consumed : remote->produced;
    const auto& producer = signal->end[sending ? side : 1 - side];
    const auto& other = signal->end[1 - side];
    const auto& window = sending ? v.transmit : v.receive;
    if (wire::load(producer.sealed))
        return {};
    if (sending)
        grow(v, mine, peer, wire::load(producer.limit), id, bytes);
    else if (flags & MSG_DONTWAIT) {
        // Drain loops typically end in one empty recvmsg. Avoid claiming
        // and then dirtying the consumer cursor just to report EAGAIN.
        // The empty snapshot precedes the final seal/revocation check.
        const auto head = wire::load(mine.position);
        const auto tail = wire::load(peer.position);
        if ((head & ~wire::mask) == wire::valid && (tail & ~wire::mask) == wire::valid &&
            !wire::distance(head, tail) && !wire::load(producer.sealed) && wire::load(v.active))
            return Result::completed(-EAGAIN);
    }

    // A contended cursor goes through the normal syscall. In particular
    // a signal handler must never spin on its interrupted thread.
    uint64_t start;
    if (!mine.acquire(start))
        return {};
    auto position = sending || (flags & MSG_DONTWAIT)
                        ? wire::load(peer.position)
                        : incoming(*remote, start, &signal->end[side], &mine);
    // Drop the claim before parking, even on a single-reader stream. A
    // competing receive or signal handler can still make progress. After
    // one wake, retry the ordinary read path if somebody beat us to it.
    if (!sending && !(flags & MSG_DONTWAIT) && !wire::distance(start, position) &&
        !wire::load(signal->end[side].nonblocking)) {
        mine.cancel();
        if (const auto status = local_notify(TU_BINDING_WAIT, id)) {
            if (status == -EINTR || status == -ECANCELED)
                return Result::completed(status);
            return wire::load(v.open) ? Result{} : Result::completed(-EBADF);
        }
        if (!wire::load(v.open))
            return Result::completed(-EBADF);
        if (!mine.acquire(start))
            return {};
        position = wire::load(peer.position);
    }
    const auto capacity = wire::load(window.capacity);
    const auto used = sending ? wire::distance(position, start) : wire::distance(start, position);
    const auto limit = wire::load(producer.limit);
    const auto bound = capacity < limit ? capacity : limit;
    const auto room = sending ? (bound > used ? bound - used : 0) : used;
    if (used > capacity || wire::load(producer.sealed) || !wire::load(v.active)) {
        mine.cancel();
        return {};
    }
    if (!room) {
        // A full direct window may leave room in the logical socket. In
        // that case the kernel can append a mediated tail or grow the queue.
        // An empty, unsealed read needs no syscall in a nonblocking loop.
        const bool would_block =
            (!sending || used >= limit) &&
            ((flags & MSG_DONTWAIT) || wire::load(signal->end[side].nonblocking));
        mine.cancel();
        return would_block ? Result::completed(-EAGAIN) : Result{};
    }
    const auto count = unsigned(bytes < room ? bytes : room);
    const auto move = [&](unsigned i, size_t offset, unsigned, unsigned n) {
        const auto base = wire::load(window.address[i]);
        return base && vectors.move(base + offset, n, sending);
    };
    bool copied = wire::visit(start, count, capacity, move);
    if (copied && !sending) {
        auto out = h;
        out.msg_flags = 0;
        out.msg_namelen = 0;
        out.msg_controllen = 0;
        copied = !tunix_copy_checked(header, &out, sizeof(out));
    }
    if (!copied) {
        mine.cancel();
        return Result::completed(-EFAULT);
    }
    const bool peek = flags & MSG_PEEK;
    if (!mine.publish(start, peek ? 0 : count)) {
        // No change to the stream. Restore the caller's control capacity
        // before retrying through the kernel after a competing raw read.
        if (!sending && tunix_copy_checked(header, &h, sizeof(h)))
            return Result::completed(-EFAULT);
        return {};
    }
    __atomic_add_fetch(&mine.calls, 1, __ATOMIC_RELAXED);
    if (!peek) {
        __atomic_add_fetch(&mine.bytes, count, __ATOMIC_RELAXED);
        // Publication precedes looking for a sleeper. Its subscription
        // precedes the final predicate check. Never retry published bytes.
        if (wire::load(sending ? other.poll_read : other.poll_write) ||
            wire::load(sending ? other.readers : other.writers)) {
            __atomic_add_fetch(&mine.kicks, 1, __ATOMIC_RELAXED);
            // Kernels predating scalar notifications reject the protocol
            // argument before any effect. Only retry the idempotent kick.
            if (local_notify(TU_BINDING_KICK, id) == -EINVAL)
                control(TU_BINDING_KICK, id);
        }
    }
    return Result::completed(count);
}
} // namespace tunix::dispatch

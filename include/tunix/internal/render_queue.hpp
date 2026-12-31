// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <errno.h>
#include <tunix/render_queue.h>
#include <tunix/service_io.h>

// Shared by the native driver SDK and libc. Never dereference addresses
// from peer-writable pages, including after a fork or concurrent withdrawal.
namespace tunix::render::ring {
using Queue = tunix_render_queue;

inline bool active(const Queue& q) {
    return __atomic_load_n(&q.view->state, __ATOMIC_ACQUIRE) == TU_RENDER_QUEUE_ACTIVE;
}

inline uint64_t incoming(const Queue& q) {
    return __atomic_load_n(&q.peer->published, __ATOMIC_ACQUIRE);
}

inline uint32_t index(const Queue& q, uint64_t pos) {
    return uint32_t(pos) & (q.capacity - 1);
}

inline bool attach(Queue& q, int fd, uint64_t offer, uint32_t minimum) {
    tunix_service_binding b{1,       sizeof(b), TU_INTERFACE_RENDER_QUEUE, 0, fd, 0, offer, 0,
                            minimum, 0};
    if (tunix_service_binding_control(TU_BINDING_ENROLL, &b))
        return false;
    const auto* view = reinterpret_cast<const tunix_render_queue_view*>(b.control);
    // A concurrent close can already have replaced the control page with
    // zeros. Cache both addresses before the final liveness check. Addresses
    // obtained from a live view always continue to map at least inert pages.
    auto local = __atomic_load_n(&view->local, __ATOMIC_RELAXED);
    auto peer = __atomic_load_n(&view->peer, __ATOMIC_RELAXED);
    if (!local || !peer || !__atomic_load_n(&view->state, __ATOMIC_ACQUIRE)) {
        b = {1, sizeof(b), TU_INTERFACE_RENDER_QUEUE, 0, -1, 0, b.identity, 0, 0, 0};
        tunix_service_binding_control(TU_BINDING_RELEASE, &b);
        errno = EPIPE;
        return false;
    }
    q = {view,
         reinterpret_cast<tunix_render_cursor*>(local),
         reinterpret_cast<const tunix_render_cursor*>(peer),
         b.identity,
         0,
         0,
         0,
         b.sequence,
         fd};
    return true;
}

inline bool release(Queue& q) {
    tunix_service_binding b{1, sizeof(b), TU_INTERFACE_RENDER_QUEUE, 0, -1, 0, q.identity, 0, 0, 0};
    q = {};
    return !tunix_service_binding_control(TU_BINDING_RELEASE, &b);
}

// Pair the publication with arm()'s store/load barrier. Either the
// recheck sees the new tail, or the writer observes interest and kicks.
// An arm left set while servicing a request can only add a spurious wake.
inline void arm(const Queue& q) {
    __atomic_store_n(&q.local->armed, 1u, __ATOMIC_SEQ_CST);
}

inline void disarm(const Queue& q) {
    __atomic_store_n(&q.local->armed, 0u, __ATOMIC_RELEASE);
}

inline bool publish(const Queue& q) {
    // Only an empty -> nonempty transition needs a doorbell. A lagging
    // head keeps the socket level-ready. If the reader catches up during
    // publication it must see this tail on its next arm-and-recheck. Use
    // the previous tail from the same exchange that orders the arm load.
    // Neither hint grants credit or identifies a completed operation.
    const auto before = __atomic_exchange_n(&q.local->published, q.sent, __ATOMIC_SEQ_CST);
    return !__atomic_load_n(&q.peer->armed, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&q.peer->consumed, __ATOMIC_ACQUIRE) != before ||
           !tunix_render_queue_kick(q.identity);
}
}

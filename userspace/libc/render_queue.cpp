// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "wait_event.hpp"
#include <tunix/internal/render_queue.hpp>
#include <tunix/render_selection.h>
#include <poll.h>
#include <string.h>

namespace {
using namespace tunix::render;

int fail(int error) {
    errno = error;
    return -1;
}

// A short hardware handoff can complete without entering the kernel at
// either endpoint. A long render or a preempted driver parks the caller on
// the original FD, which also reports revocation, exit and driver restart.
int await(const ring::Queue& q) {
    if (tunix::sync::wait_publication(&q.peer->published, q.received) &&
        ring::incoming(q) != q.received)
        return 0;
    ring::arm(q);
    pollfd fd{q.fd, POLLPRI, 0};
    int error = 0;
    while (ring::active(q) && ring::incoming(q) == q.received) {
        const auto count = poll(&fd, 1, 5000); // Same progress deadline as packet control.
        if (count > 0 && (fd.revents & POLLPRI))
            break;
        if (count < 0 && errno == EINTR)
            continue;
        error = count == 0 ? ETIMEDOUT : count > 0 ? EPIPE : errno;
        break;
    }
    ring::disarm(q);
    return error;
}
}

extern "C" int tunix_render_queue_open(tunix_render_queue* q, int fd, uint64_t* sequence,
                                       uint32_t minimum) {
    if (!q || !sequence || *sequence >= UINT64_MAX - 1)
        return fail(EINVAL);
    *q = {};
    if (!ring::attach(*q, fd, 0, minimum))
        return 0;

    tunix_render_request request{};
    request.sequence = ++*sequence;
    request.operation = TU_RENDER_OPEN_QUEUE;
    request.arguments.queue.offer = q->identity;
    tunix_render_completion result;
    if (tunix_render_exchange(fd, &request, sizeof(request), -1, &result, nullptr))
        return -1;
    if (result.error) {
        if (!ring::release(*q))
            return -1;
        errno = result.error;
        return 0;
    }
    if (!ring::active(*q))
        return fail(EPIPE);
    q->sequence = *sequence;
    return 1;
}

extern "C" int tunix_render_queue_close(tunix_render_queue* q, uint64_t* sequence) {
    if (!q || !q->view || !sequence || *sequence >= UINT64_MAX - 1)
        return fail(EINVAL);
    if (!ring::active(*q))
        return fail(EPIPE);
    if (q->sent != q->received)
        return fail(EBUSY);

    tunix_render_request request{};
    request.sequence = ++*sequence;
    request.operation = TU_RENDER_CLOSE_QUEUE;
    request.arguments.queue.offer = q->identity;
    tunix_render_completion result;
    if (tunix_render_exchange(q->fd, &request, sizeof(request), -1, &result, nullptr) ||
        !ring::release(*q))
        return -1;
    return result.error ? fail(result.error) : 0;
}

extern "C" int tunix_render_queue_submit(tunix_render_queue* q, const void* packets, size_t count) {
    if (!q || !q->view || !packets || !count)
        return fail(EINVAL);
    if (!ring::active(*q))
        return fail(EPIPE);
    // Reserve both SQ space and CQ credit. The dispatcher never blocks on
    // a slow reader and cannot overwrite a response the client still needs.
    if (count > q->capacity - (q->sent - q->received))
        return fail(EAGAIN);
    const auto* input = static_cast<const unsigned char*>(packets);
    auto* records = reinterpret_cast<tunix_render_request*>(q->local + 1);
    uint64_t last = q->sequence;
    for (size_t i = 0; i < count; ++i) {
        auto& record = records[ring::index(*q, q->sent + i)];
        memcpy(&record, input + i * sizeof(record), sizeof(record));
        // Controls between drained batches can advance the sequence. A
        // nonempty prefix has no gaps and must never wrap to a stale ID.
        if (record.sequence <= last || record.sequence == UINT64_MAX ||
            ((i || q->sent != q->received) && record.sequence != last + 1))
            return fail(EINVAL);
        last = record.sequence;
    }
    q->sequence = last;
    q->sent += count;
    return ring::publish(*q) && ring::active(*q) ? 0 : fail(EPIPE);
}

extern "C" int tunix_render_queue_receive(tunix_render_queue* q, tunix_render_completion* result,
                                          int nonblocking) {
    if (!q || !q->view || !result || q->received == q->sent)
        return fail(EINVAL);
    if (ring::incoming(*q) == q->received) {
        if (!ring::active(*q))
            return fail(EPIPE);
        if (nonblocking)
            return fail(EAGAIN);
        if (int error = await(*q))
            return fail(error);
    }
    const auto available = ring::incoming(*q) - q->received;
    const auto pending = q->sent - q->received;
    if (!available || available > pending || !ring::active(*q))
        return fail(EPIPE);
    const auto* replies = reinterpret_cast<const tunix_render_completion*>(q->peer + 1);
    auto reply = replies[ring::index(*q, q->received)];
    __asm__ volatile("" : "+m"(reply) : : "memory");
    if (!ring::active(*q))
        return fail(EPIPE);
    if (reply.sequence != q->sequence - pending + 1)
        return fail(EPROTO);
    *result = reply;
    __atomic_store_n(&q->local->consumed, ++q->received, __ATOMIC_RELEASE);
    return 0;
}

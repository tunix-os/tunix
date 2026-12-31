// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/internal/render_queue.hpp>
#include <errno.h>

namespace tunix::render::detail {
/** One ordered stream per context. Only the driver owns the working cursor.
 * Socket control records enter at a drained boundary. Replacing an empty
 * queue never resets the context sequence or its hardware timeline. */
struct SubmissionQueue {
    ring::Queue queue;
    uint64_t offer;

    bool attached() const {
        return queue.view;
    }

    int open(int fd, uint64_t identity) {
        if (!identity || attached())
            return EINVAL;
        if (!ring::attach(queue, fd, identity, 0))
            return errno;
        offer = identity;
        ring::arm(queue);
        return 0;
    }

    bool drained() const {
        return ring::incoming(queue) == queue.sent &&
               __atomic_load_n(&queue.peer->consumed, __ATOMIC_ACQUIRE) == queue.sent;
    }

    int close(uint64_t identity) {
        if (!attached() || offer != identity)
            return EINVAL;
        if (!drained())
            return EBUSY;
        return ring::release(queue) ? 0 : errno;
    }

    /** Validate the entire published prefix against the CQ credit returned
     * by the client. A claimed consumer past our private tail wraps the
     * subtraction and fails. Never wait for CQ space in the dispatcher. */
    bool available(uint64_t& count) const {
        const auto end = ring::incoming(queue);
        const auto head = __atomic_load_n(&queue.peer->consumed, __ATOMIC_ACQUIRE);
        count = end - queue.sent;
        return count <= queue.capacity && queue.sent - head <= queue.capacity - count;
    }

    /** Take a private snapshot before inspecting even the opcode. The
     * compiler barrier prevents re-fetching fields after validation. */
    void read(tunix_render_request& snapshot) const {
        const auto* records = reinterpret_cast<const tunix_render_request*>(queue.peer + 1);
        __builtin_memcpy(&snapshot, records + ring::index(queue, queue.sent), sizeof(snapshot));
        __asm__ volatile("" : "+m"(snapshot) : : "memory");
    }

    void record(const tunix_render_completion& response) {
        auto* records = reinterpret_cast<tunix_render_completion*>(queue.local + 1);
        records[ring::index(queue, queue.sent++)] = response;
    }

    bool publish() {
        __atomic_store_n(&queue.local->consumed, queue.sent, __ATOMIC_RELEASE);
        return ring::publish(queue);
    }
};
}

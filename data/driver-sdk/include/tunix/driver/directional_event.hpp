// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/abi.h>
#include <errno.h>
#include <limits.h>
struct timespec;
extern "C" int futex(uint32_t*, int, uint32_t, const struct timespec*);
#include <tunix/event.h>

namespace tunix::service {
/** Single-writer half of a directional notification. The peer maps this page
 * read-only: it can observe sequence/ticket, never modify or disarm this owner.
 * Keep on spare cursor-page cache lines, outside the ring cursor wire record.
 */
struct alignas(64) DirectionalState {
    uint64_t sequence{};
    uint64_t reserved[7]{};
    alignas(64) uint64_t armed{};
    uint64_t padding[7]{};
};

/** One producer and one consumer per endpoint, serialized by its logical owner.
 * Capture before scanning. Every park gets a fresh ticket; matched wakes coalesce
 * for that peer ticket. A wake is advisory, never a completion/retirement.
 * Both mappings outlive every wait and publication; control FDs detect peer loss.
 */
class DirectionalEvent {
    DirectionalState* own_{};
    const DirectionalState* peer_{};
    uint64_t observed_{}, ticket_{}, notified_{};

public:
    uint64_t publications{}, wakes{};
    void bind(DirectionalState* own, const DirectionalState* peer) {
        own_ = own;
        peer_ = peer;
        observed_ = ticket_ = notified_ = publications = wakes = 0;
    }
    bool active() const { return own_ != nullptr; }
    void capture() { observed_ = __atomic_load_n(&peer_->sequence, __ATOMIC_ACQUIRE); }
    tunix_event_spec predicate() const { return {uintptr_t(&peer_->sequence), observed_}; }

    int publish() {
        __atomic_add_fetch(&own_->sequence, uint64_t(1), __ATOMIC_SEQ_CST);
        ++publications;
        const auto armed = __atomic_load_n(&peer_->armed, __ATOMIC_SEQ_CST);
        if (!armed || armed == notified_)
            return 0;
        const int matched = futex(reinterpret_cast<uint32_t*>(&own_->sequence),
                                  TU_FUTEX_WAKE, INT32_MAX, nullptr);
        if (matched < 0)
            return errno;
        // The consumer can capture our increment, arm, and only then enter
        // the kernel. A wake matching nobody cannot discharge that ticket.
        if (matched)
            notified_ = armed;
        ++wakes;
        return 0;
    }
    int arm() {
        if (ticket_ == UINT64_MAX)
            return EOVERFLOW; // Never reuse a live endpoint's wait ticket.
        __atomic_store_n(&own_->armed, ++ticket_, __ATOMIC_SEQ_CST);
        return 0;
    }
    void disarm() { __atomic_store_n(&own_->armed, uint64_t(0), __ATOMIC_SEQ_CST); }
};
}

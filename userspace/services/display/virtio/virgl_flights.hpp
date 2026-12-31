// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include "../../../../data/driver-sdk/include/tunix/driver/render_contract.hpp"

namespace tunix::display::virtio {
using tunix::render::RenderTimeline;

enum class SnapshotResult : uint8_t { ready, pending, failed };

/** Only a private, unpinned backing can accept a later write on the same
 * command stream. Retire in stream order, including failures, but let
 * only the latest write expose a result. A ready snapshot can outlive
 * its producer, so no stream pointer survives retirement. */
struct SnapshotReceipt {
    RenderTimeline* writer{};
    uint64_t point{};
    SnapshotResult state{};
};

/** A publication which passed the device's notification test needs one
 * doorbell before blocking. Several can share the write. Publishers hold
 * the queue mutex, but the dispatcher's end-of-batch flush need not take
 * it. Claim before writing so a concurrent publication cannot be lost. */
class QueueNotification {
    bool pending_{};

public:
    void request() {
        __atomic_store_n(&pending_, true, __ATOMIC_RELEASE);
    }

    template <class Notify> void flush(Notify notify) {
        if (__atomic_load_n(&pending_, __ATOMIC_RELAXED) &&
            __atomic_exchange_n(&pending_, false, __ATOMIC_ACQUIRE))
            notify();
    }
};

/** Render dispatcher only. Isolated presentations interrupt normally. During
 * a burst, each submit harvests the previous completions and the dispatcher
 * schedules one last scan if submissions stop. This bounds the extra delay
 * to a small fraction of a display frame without a periodic idle timer.
 * All times are monotonic ns. A missing clock always selects interrupts. */
class PresentationBurst {
    uint64_t recent_until_{};
    uint64_t poll_at_ = UINT64_MAX;

public:
    static constexpr uint64_t interval_ns = 125000;

    bool begin(uint64_t now) {
        const auto previous = recent_until_;
        recent_until_ = now < UINT64_MAX - interval_ns ? now + interval_ns : 0;
        return recent_until_ && now < previous;
    }

    // Call only after a fresh used-ring check. A timeout never retires work.
    void scanned(bool deferred) {
        poll_at_ = deferred ? recent_until_ : UINT64_MAX;
    }

    template <class Clock, class Rearm> uint64_t deadline(Clock now, Rearm rearm) {
        if (poll_at_ != UINT64_MAX && now() >= poll_at_) {
            poll_at_ = UINT64_MAX;
            rearm();
        }
        return poll_at_;
    }
};

/** One record per available command/reply descriptor pair. The active range
 * consists of consecutive device fences. Out-of-order used entries release
 * descriptors immediately, but retire client sequences only in issue order.
 * A render context (including its mapped status) outlives its last record. */
class VirglFlights {
    struct Record {
        RenderTimeline* client;
        SnapshotReceipt* snapshot;
        uint64_t sequence;
        size_t end;
        bool done, failed;
    };

    Record* slots_{};
    unsigned depth_{}, count_{}, pending_{};
    uint64_t first_{};
    size_t head_{}, tail_{};

public:
    VirglFlights() = default;
    VirglFlights(const VirglFlights&) = delete;
    VirglFlights& operator=(const VirglFlights&) = delete;

    ~VirglFlights() {
        free(slots_);
    }

    bool prepare(unsigned depth) {
        if (!slots_) {
            slots_ = static_cast<Record*>(calloc(depth, sizeof(Record)));
            depth_ = depth;
        }
        return slots_ && depth && depth == depth_;
    }

    unsigned pending() const {
        return pending_;
    }

    bool full() const {
        return count_ == depth_;
    }

    /// The trailing gap on wrap stays reserved until every older slice retires.
    bool reserve(size_t extent, size_t bytes, size_t& offset) const {
        if (full() || !bytes || bytes > extent)
            return false;
        offset = tail_;
        if (!count_)
            return true;
        if (tail_ <= head_)
            return bytes <= head_ - tail_;
        if (bytes <= extent - tail_)
            return true;
        offset = 0;
        return bytes <= head_;
    }

    bool publish(uint64_t fence, RenderTimeline& timeline, uint64_t sequence, size_t end,
                 SnapshotReceipt* snapshot = nullptr) {
        if (full() || (count_ && fence != first_ + count_) || !end ||
            (snapshot && (snapshot->state == SnapshotResult::failed ||
                          (snapshot->writer && snapshot->writer != &timeline))) ||
            !timeline.submit(sequence))
            return false;
        if (!count_)
            first_ = fence;
        if (snapshot)
            *snapshot = {&timeline, sequence, SnapshotResult::pending};
        slots_[fence % depth_] = {&timeline, snapshot, sequence, end, false, false};
        tail_ = end;
        ++count_;
        ++pending_;
        return true;
    }

    template <class Notify> bool complete(uint64_t fence, bool failed, Notify notify) {
        if (fence - first_ >= count_)
            return false;
        auto& record = slots_[fence % depth_];
        if (record.done)
            return false;
        record.done = true;
        record.failed = failed;
        --pending_;
        while (count_) {
            auto& head = slots_[first_ % depth_];
            if (!head.done)
                break;
            if (!head.client->finish(head.sequence, head.failed))
                return false;
            // Only the consumer disarms. A delayed producer must never clear
            // a newer wait. Consult this hint only after retiring in order.
            if (auto* status = head.client->status) {
                const auto target = __atomic_load_n(&status->wake_at, __ATOMIC_SEQ_CST);
                if (target && (head.client->lost || target <= head.sequence))
                    notify(&status->completed);
            }
            if (head.snapshot && head.snapshot->point == head.sequence) {
                head.snapshot->writer = nullptr;
                head.snapshot->state =
                    head.client->lost ? SnapshotResult::failed : SnapshotResult::ready;
            }
            head_ = head.end;
            ++first_;
            --count_;
        }
        if (!count_)
            head_ = tail_ = 0;
        return true;
    }
};
}

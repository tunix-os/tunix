// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include "../../../../data/driver-sdk/include/tunix/driver/render_contract.hpp"

namespace tunix::display::virtio {
using tunix::render::RenderTimeline;

/** Private to the queue and the texture it writes. A snapshot can outlive the
 * producing stream and its writable status page. Retire in submission order
 * so a failed earlier command also poisons a dependent blit. */
enum class SnapshotResult : uint8_t { ready, pending, failed };

/** One record per available command/reply descriptor pair. The active range
 * consists of consecutive device fences. Out-of-order used entries release
 * descriptors immediately, but retire client sequences only in issue order.
 * A render context (including its mapped status) outlives its last record. */
class VirglFlights {
    struct Record {
        RenderTimeline* client;
        SnapshotResult* snapshot;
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
                 SnapshotResult* snapshot = nullptr) {
        if (full() || (count_ && fence != first_ + count_) || !end ||
            (snapshot && *snapshot != SnapshotResult::ready) || !timeline.submit(sequence))
            return false;
        if (!count_)
            first_ = fence;
        if (snapshot)
            *snapshot = SnapshotResult::pending;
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
            if (head.snapshot)
                *head.snapshot = head.client->lost ? SnapshotResult::failed : SnapshotResult::ready;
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

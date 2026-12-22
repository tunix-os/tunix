// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace network::internet {
/** Single-owner IDs for fragmentable datagrams. Each ID is used at most once
 * in an epoch. Reuse requires an explicit whole-egress completion fence followed
 * by a two-minute hold-down, not a timeout measured from packet allocation.
 * This conservative first profile bounds non-DF admission; atomic DF traffic is
 * independent. Per-destination ID spaces are a later measured optimization.
 */
class DatagramIds {
    uint32_t issued_{}, partition_{}, partitions_ = 1, capacity_ = 65536;
    uint64_t drained_at_{};
    bool drained_{};

public:
    static constexpr uint64_t lifetime = 120000000000ull;
    static constexpr unsigned value_count = 1u << 16;

    /** Startup-only disjoint ID space for owners of the same interface. This
     * retains the quiet-time wrap rule without a shared per-packet allocator. */
    bool partition(unsigned index, unsigned count) {
        if (issued_ || drained_ || !count || count > value_count || index >= count)
            return false;
        partition_ = index;
        partitions_ = count;
        capacity_ = (value_count - 1 - index) / count + 1;
        return true;
    }

    /** Caller proves there are no retained local frames/pending datagrams or
     * outstanding driver TX leases. Repeated idle observations do not reset time. */
    void quiescent(uint64_t now) {
        if (!drained_) {
            drained_ = true;
            drained_at_ = now;
        }
    }

    /// No allocation since the last proved TX retirement needs another sample.
    bool needs_quiescence() const {
        return issued_ && !drained_;
    }

    /** Used only after the source address is no longer admitted. */
    bool forgettable(uint64_t now) const {
        return !issued_ || (drained_ && now >= drained_at_ && now - drained_at_ >= lifetime);
    }

    uint64_t retry_deadline() const {
        if (issued_ != capacity_ || !drained_ || drained_at_ > UINT64_MAX - lifetime)
            return UINT64_MAX;
        return drained_at_ + lifetime;
    }

    bool acquire(uint64_t now, uint16_t& result) {
        if (issued_ == capacity_) {
            if (!drained_ || now < drained_at_ || now - drained_at_ < lifetime)
                return false;
            issued_ = 0;
        }
        result = uint16_t(partition_ + issued_++ * partitions_);
        drained_ = false;
        return true;
    }
};
}

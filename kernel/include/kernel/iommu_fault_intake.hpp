// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::iommu {
/** Fault-attribution epoch, mutated under the engine's short IRQ-safe lock.
 * Completion readers may sample active() without the lock. A drain may clear its
 * latch only if no newer IRQ/drain began; consuming a hardware log is not proof
 * that a concurrent notification has already been attributed.
 */
class FaultIntake {
public:
    /// Return a fresh epoch, or zero on exhaustion; leaves attribution active.
    uint64_t begin() {
        __atomic_store_n(&active_, true, __ATOMIC_RELEASE);
        return epoch_ == UINT64_MAX ? 0 : ++epoch_;
    }

    /// Clear only the current epoch; stale/zero tokens leave newer intake active.
    bool finish(uint64_t observed) {
        if (!observed || observed != epoch_)
            return false;
        __atomic_store_n(&active_, false, __ATOMIC_RELEASE);
        return true;
    }

    bool active() const {
        return __atomic_load_n(&active_, __ATOMIC_ACQUIRE);
    }

private:
    uint64_t epoch_ = 0; ///< Never recycled; zero is not a valid drain token.
    bool active_ = false;
};
}

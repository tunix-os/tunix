// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/block.hpp>

namespace kernel::block {
/** Namespace-wide fence ordering for independently serialized submission lanes.
 * Callers hold one short ordering lock, after their lane lock. Payload copying,
 * allocation, device waits and queue wakeups occur outside that lock. Completion
 * releases an ordering charge, independently of later software-ticket release.
 */
class Order {
public:
    /// Cancellation is valid only before publication to hardware.
    enum class Result { completed, cancelled, failed };

    struct Stamp {
        uint64_t epoch = 0;
        bool flush = false;
        bool live = false;
        bool volatile_write = false; ///< A successful completion still needs a flush.
    };

    /** Under the ordering lock, prove that a persistence fence can return
     * immediately. Acquire the proof only after draining the caller's data.
     * The initial state, a failed flush and any outstanding request force
     * a real fence. FUA only covers the write carrying it.
     */
    bool persistent() const {
        return !volatile_ && !barrier_ && !counts_[0] && !counts_[1];
    }

    bool waiting() const {
        return barrier_;
    }

    bool can_submit(Operation operation) const {
        return operation == Operation::flush ? !barrier_ && epoch_ != UINT64_MAX
                                             : counts_[epoch_ & 1] != UINT64_MAX;
    }

    /// Invoke only after lane admission, without dropping the ordering lock.
    bool submit(Operation operation, Stamp& stamp, bool durable_write = false) {
        if (stamp.live || !can_submit(operation))
            return false;
        stamp = {epoch_, operation == Operation::flush, true,
                 operation == Operation::write && !durable_write};
        if (stamp.flush) {
            barrier_ = true;
            cancelled_ = false;
            fence_ = epoch_++;
        } else {
            ++counts_[epoch_ & 1];
        }
        return true;
    }

    bool runnable(const Stamp& stamp) const {
        if (!stamp.live)
            return false;
        if (stamp.flush)
            return barrier_ && !cancelled_ && stamp.epoch == fence_ && !counts_[fence_ & 1];
        return !barrier_ || stamp.epoch == fence_;
    }

    /// Known completion or queued cancellation only; uncertain DMA stays charged.
    bool finish(Stamp& stamp, Result result = Result::completed) {
        const bool cancelled = result == Result::cancelled;
        const bool failed = result == Result::failed;
        if (!stamp.live || (!cancelled && !runnable(stamp)))
            return false;
        if (stamp.flush) {
            if (!barrier_ || cancelled_ || stamp.epoch != fence_)
                return false;
            cancelled_ = cancelled;
            if (!counts_[fence_ & 1])
                barrier_ = false;
        } else {
            if ((stamp.epoch != epoch_ && (!barrier_ || stamp.epoch != fence_)) ||
                !counts_[stamp.epoch & 1])
                return false;
            --counts_[stamp.epoch & 1];
            if (barrier_ && cancelled_ && !counts_[fence_ & 1])
                barrier_ = false;
        }
        // A later epoch may already be queued, but cannot complete before
        // this barrier. Charge ordinary writes on completion so a new write
        // can never be cleared by an older flush. Cancellation is only for
        // unpublished commands and cannot establish durability.
        if (!cancelled) {
            if (stamp.flush)
                volatile_ = failed;
            else if (stamp.volatile_write || failed)
                volatile_ = true;
        }
        stamp.live = false;
        return true;
    }

private:
    uint64_t epoch_ = 1, fence_ = 0, counts_[2]{};
    bool barrier_ = false, cancelled_ = false;
    bool volatile_ = true; ///< Inherited device state is unknown until the first successful flush.
};
}

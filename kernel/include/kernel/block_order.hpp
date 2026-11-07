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
    struct Stamp {
        uint64_t epoch = 0;
        bool flush = false;
        bool live = false;
    };

    bool waiting() const { return barrier_; }

    bool can_submit(Operation operation) const {
        return operation == Operation::flush ? !barrier_ && epoch_ != UINT64_MAX
                                             : counts_[epoch_ & 1] != UINT64_MAX;
    }

    /// Invoke only after lane admission, without dropping the ordering lock.
    bool submit(Operation operation, Stamp& stamp) {
        if (stamp.live || !can_submit(operation))
            return false;
        stamp = {epoch_, operation == Operation::flush, true};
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
    bool finish(Stamp& stamp, bool cancelled = false) {
        if (!stamp.live)
            return false;
        if (stamp.flush) {
            if (!barrier_ || cancelled_ || stamp.epoch != fence_ ||
                (!cancelled && counts_[fence_ & 1]))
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
        stamp.live = false;
        return true;
    }

private:
    uint64_t epoch_ = 1, fence_ = 0, counts_[2]{};
    bool barrier_ = false, cancelled_ = false;
};
}

#pragma once
#include <stdint.h>

namespace network::runtime {
/** Owner-local round robin over a fixed set of source/class pairs.
 * A successful step consumes one shared turn credit, rather than multiplying
 * credits by source count. The cursor survives turn boundaries so even a
 * one-item budget visits every hot lane. False means no runnable work there.
 * No allocation, locks or scheduler affinity are involved.
 */
class WorkSchedule {
    unsigned cursor_{};

public:
    struct Result {
        unsigned items{};
        bool limited{}; ///< Rescan without parking: queued work may remain.
    };

    /** Check elapsed time and service timers after bounded groups of callbacks.
     * The time ceiling is a checkpoint target, not callback preemption. Clock
     * reads belong to the checkpoint callback, not every item; its true result
     * ends this turn independently of the remaining item credit.
     * Callbacks run to completion and must not reenter this scheduler.
     */
    template <class Step, class Checkpoint>
    Result run(unsigned lanes, unsigned maximum, unsigned interval, Step step,
               Checkpoint checkpoint) {
        Result result;
        if (!lanes || !maximum || !interval)
            return result; // Public tuning rejects these values before entry.
        unsigned empty = 0, since = 0;
        while (empty < lanes) {
            if (cursor_ >= lanes)
                cursor_ = 0;
            const auto lane = cursor_++;
            if (!step(lane)) {
                ++empty;
                continue;
            }
            empty = 0;
            ++result.items;
            const bool check = ++since == interval;
            if (check)
                since = 0;
            const bool stop = check && checkpoint();
            if (result.items == maximum || stop) {
                result.limited = true;
                return result;
            }
        }
        return result;
    }
};

/** Live per-provider settings. Serialized configuration publication precedes
 * atomic owner loads. Existing net.worker_batch remains the copied-command
 * allowance; cross-owner credit is a separate total, independent of lane count.
 */
struct WorkSettings {
    enum Key { cross_items, cross_us, timer_items, direct_batch, hint_batch, count };

    struct Description {
        const char* name;
        const char* unit;
        unsigned initial, minimum, maximum;
    };

    inline static constexpr Description descriptions[count]{
        {"net.work.cross_items", "items", 96, 1, 4096},
        {"net.work.cross_us", "us", 1000, 1, 100000},
        {"net.work.timer_items", "items", 32, 1, 256},
        {"net.work.direct_batch", "requests", 16, 1, 512},
        {"net.work.hint_batch", "messages", 32, 1, 256}};
    unsigned values[count]{96, 1000, 32, 16, 32};

    unsigned load(unsigned key) const {
        return __atomic_load_n(&values[key], __ATOMIC_ACQUIRE);
    }

    bool set(unsigned key, uint64_t value) {
        if (key >= count || value < descriptions[key].minimum || value > descriptions[key].maximum)
            return false;
        __atomic_store_n(&values[key], unsigned(value), __ATOMIC_RELEASE);
        return true;
    }
};
}

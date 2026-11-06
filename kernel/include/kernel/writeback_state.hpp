#pragma once
#include <stdint.h>

namespace kernel::cache {
/** Physical-page dependency union. The inode owner serializes mutation; overflow
 * requests a complete mount drain instead of dropping an unrepresented range.
 * @see [Synchronization contracts](filesystem-sync.md)
 */
struct SyncRanges {
    struct Range {
        uint64_t first; ///< First absolute physical cache-page index.
        uint64_t count; ///< Number of pages in this half-open range.
    };

    static constexpr unsigned capacity = 128;
    Range ranges[capacity]{};
    unsigned used = 0; ///< Sorted, disjoint entries in ranges; adjacency is coalesced.
    bool overflow = false; ///< Sticky until full closure succeeds; never omit dependencies.

    /// Reset after successful persistence, or before admitting any publications.
    void clear() {
        used = 0;
        overflow = false;
    }

    void add(uint64_t first, uint64_t count) {
        if (!count || overflow)
            return;
        if (count > UINT64_MAX - first) {
            overflow = true;
            return;
        }
        auto end = first + count;
        unsigned at = 0;
        while (at < used && ranges[at].first + ranges[at].count < first)
            ++at;
        unsigned last = at;
        while (last < used && ranges[last].first <= end) {
            if (ranges[last].first < first)
                first = ranges[last].first;
            if (ranges[last].first + ranges[last].count > end)
                end = ranges[last].first + ranges[last].count;
            ++last;
        }
        if (at == last && used == capacity) {
            overflow = true;
            return;
        }
        if (last == at) {
            for (unsigned i = used; i > at; --i)
                ranges[i] = ranges[i - 1];
            ++used;
        } else {
            for (unsigned i = last; i < used; ++i)
                ranges[at + 1 + i - last] = ranges[i];
            used -= last - at - 1;
        }
        ranges[at] = {first, end - first};
    }
};

/** Lock-free error publication and per-open-description observation. Saturation
 * reports persistently rather than recycle a generation and hide an error.
 * @see [Synchronization contracts](filesystem-sync.md)
 */
class WritebackErrors {
    uint64_t state_ = 0; ///< Upper 32 bits: saturating sequence; lower 32: signed errno.

public:
    /// Snapshot at open; each distinct open description starts at this sequence.
    uint64_t sample() const {
        return __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    }

    /// Publish a negative errno, independently of dirty page residency.
    void record(long error) {
        auto old = sample();
        for (;;) {
            auto sequence = uint32_t(old >> 32);
            if (sequence != UINT32_MAX)
                ++sequence;
            const uint64_t next = (uint64_t(sequence) << 32) | uint32_t(int32_t(error));
            if (__atomic_compare_exchange_n(&state_, &old, next, false, __ATOMIC_RELEASE,
                                            __ATOMIC_ACQUIRE))
                return;
        }
    }

    /// Consume the latest unseen failure. A shared cursor never moves backward.
    /// This observes events only; backend poison and DMA ownership are separate.
    long observe(uint64_t& cursor) const {
        const auto value = sample();
        if (!value)
            return 0;
        if (uint32_t(value >> 32) == UINT32_MAX)
            return long(int32_t(value));
        auto old = __atomic_load_n(&cursor, __ATOMIC_ACQUIRE);
        while ((old >> 32) < (value >> 32)) {
            if (__atomic_compare_exchange_n(&cursor, &old, value, false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
                return long(int32_t(value));
        }
        return 0;
    }
};
}

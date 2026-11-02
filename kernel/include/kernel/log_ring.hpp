#pragma once
#include <tunix/kernel_log.h>
#include <stddef.h>

namespace kernel::logging {
struct Cursor {
    uint64_t sequence = 1, dropped = 0;
};

struct End {
    uint64_t sequence = UINT64_MAX, dropped = UINT64_MAX;
};
enum class Read { record, empty, busy };

// Writers only try the lock, including on the shared early ring. Readers hold
// it for one copied record and never pin a slot across user access. Normal
// callers mask IRQs so a writer cannot interrupt its own critical section.
template <size_t Capacity> class Ring {
public:
    static_assert(Capacity > 0);

    bool append(tunix_log_record record) {
        if (__atomic_exchange_n(&locked_, true, __ATOMIC_ACQUIRE)) {
            lose();
            return false;
        }
        if (sequence_ == UINT64_MAX - 1) {
            unlock();
            lose();
            return false;
        }
        record.sequence = ++sequence_;
        records_[(sequence_ - 1) % Capacity] = record;
        __atomic_store_n(&published_, sequence_, __ATOMIC_RELEASE);
        unlock();
        return true;
    }

    End end() const {
        return {__atomic_load_n(&published_, __ATOMIC_ACQUIRE),
                __atomic_load_n(&dropped_, __ATOMIC_ACQUIRE)};
    }

    bool ready(Cursor cursor, End limit) const {
        const auto now = end();
        return cursor.sequence <= minimum(now.sequence, limit.sequence) ||
               cursor.dropped < minimum(now.dropped, limit.dropped);
    }

    Read read(Cursor cursor, End limit, tunix_log_record& out, Cursor& next) {
        if (__atomic_exchange_n(&locked_, true, __ATOMIC_ACQUIRE))
            return Read::busy;
        const auto last = minimum(sequence_, limit.sequence);
        const auto first = sequence_ >= Capacity ? sequence_ - Capacity + 1 : 1;
        const auto dropped = minimum(__atomic_load_n(&dropped_, __ATOMIC_ACQUIRE), limit.dropped);
        const auto skipped = cursor.sequence < first && cursor.sequence <= last
                                 ? minimum(first, last + 1) - cursor.sequence
                                 : 0;
        next = cursor;
        if (skipped || dropped > cursor.dropped) {
            out = {};
            out.version = TU_LOG_VERSION;
            out.bytes = sizeof(out);
            out.flags = TU_LOG_LOSS;
            const auto contention = dropped - cursor.dropped;
            out.lost = UINT64_MAX - skipped < contention ? UINT64_MAX : skipped + contention;
            next.sequence += skipped;
            next.dropped = dropped;
            out.sequence = next.sequence;
            unlock();
            return Read::record;
        }
        if (cursor.sequence <= last) {
            out = records_[(cursor.sequence - 1) % Capacity];
            ++next.sequence;
            unlock();
            return Read::record;
        }
        unlock();
        return Read::empty;
    }

private:
    static uint64_t minimum(uint64_t a, uint64_t b) {
        return a < b ? a : b;
    }

    void unlock() {
        __atomic_store_n(&locked_, false, __ATOMIC_RELEASE);
    }

    void lose() {
        // Saturation preserves monotonic loss accounting for arbitrarily long
        // uptime. This contends only with writers to this ring, never readers.
        auto value = __atomic_load_n(&dropped_, __ATOMIC_RELAXED);
        while (value != UINT64_MAX &&
               !__atomic_compare_exchange_n(&dropped_, &value, value + 1, true, __ATOMIC_RELEASE,
                                            __ATOMIC_RELAXED)) {
        }
    }

    tunix_log_record records_[Capacity]{};
    uint64_t sequence_ = 0, published_ = 0, dropped_ = 0;
    bool locked_ = false;
};
}

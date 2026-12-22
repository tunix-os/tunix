// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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
class Ring {
public:
    constexpr Ring() = default;

    constexpr Ring(tunix_log_record* records, size_t count) : records_(records), count_(count) {}

    /// Bind permanent storage before publishing the ring to writers/readers.
    void bind(tunix_log_record* records, size_t count) {
        records_ = records;
        count_ = count;
    }

    bool append(tunix_log_record record, bool deferred = false) {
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
        records_[index(sequence_ - 1)] = record;
        __atomic_store_n(&published_, sequence_, __ATOMIC_RELEASE);
        if (deferred) {
            if (!first_deferred_)
                __atomic_store_n(&first_deferred_, sequence_, __ATOMIC_RELAXED);
            __atomic_store_n(&last_deferred_, sequence_, __ATOMIC_RELEASE);
        }
        unlock();
        return true;
    }

    End end() const {
        return {__atomic_load_n(&published_, __ATOMIC_ACQUIRE),
                __atomic_load_n(&dropped_, __ATOMIC_ACQUIRE)};
    }

    /// Bound console scans to the extent containing asynchronously printed records.
    End deferred_end(Cursor& cursor) const {
        const auto last = __atomic_load_n(&last_deferred_, __ATOMIC_ACQUIRE);
        if (last && cursor.sequence == 1)
            cursor.sequence = __atomic_load_n(&first_deferred_, __ATOMIC_RELAXED);
        return {last, 0};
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
        const auto first = sequence_ >= count_ ? sequence_ - count_ + 1 : 1;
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
            out = records_[index(cursor.sequence - 1)];
            ++next.sequence;
            unlock();
            return Read::record;
        }
        unlock();
        return Read::empty;
    }

private:
    size_t index(uint64_t sequence) const {
        const auto mask = count_ - 1;
        return count_ & mask ? sequence % count_ : sequence & mask;
    }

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

    tunix_log_record* records_ = nullptr;
    size_t count_ = 0;
    uint64_t sequence_ = 0, published_ = 0, dropped_ = 0;
    uint64_t first_deferred_ = 0, last_deferred_ = 0;
    bool locked_ = false;
};

/** Linux-style byte requests with K/M/G units. The maximum request follows
 * printk's 2 GiB log-buffer limit; overflow and malformed units refuse. */
inline bool parse_buffer_size(const uint8_t* text, size_t length, uint64_t& bytes) {
    if (!length || !text)
        return false;
    size_t at = 0;
    uint64_t value = 0;
    while (at < length && text[at] >= '0' && text[at] <= '9') {
        const unsigned digit = text[at++] - '0';
        if (value > (UINT64_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    if (!at || length - at > 1)
        return false;
    unsigned shift = 0;
    if (at < length) {
        switch (text[at] | 32) {
        case 'k':
            shift = 10;
            break;
        case 'm':
            shift = 20;
            break;
        case 'g':
            shift = 30;
            break;
        default:
            return false;
        }
    }
    constexpr uint64_t maximum = uint64_t(1) << 31;
    bytes = value > (maximum >> shift) ? maximum : value << shift;
    if (bytes) {
        uint64_t rounded = 1;
        while (rounded < bytes)
            rounded <<= 1;
        bytes = rounded;
    }
    return true;
}

}

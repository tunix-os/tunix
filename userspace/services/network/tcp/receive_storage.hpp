#pragma once
#include "receive_pool.hpp"
#include "receive_bitmap.hpp"
#include "../internet/wire.hpp"

namespace network::tcp {
/** Embedded storage policy retained for small standalone protocol fixtures.
 * Offsets are relative to the current consumed prefix; advance changes the
 * physical origin without moving payload. Both policies share this contract. */
template <unsigned Capacity> class InlineReceiveStorage {
    uint8_t bytes_[Capacity]{}, present_[Capacity / 8]{};
    unsigned head_{};

public:
    static constexpr unsigned initial_capacity = Capacity;
    explicit InlineReceiveStorage(ReceivePool* = nullptr) {}
    static constexpr unsigned funding_chunks(unsigned) { return 0; }
    bool reserve(unsigned bytes) { return bytes <= Capacity; }
    void trim(unsigned) {}
    void reset() {
        memset(present_, 0, sizeof(present_));
        head_ = 0;
    }
    void advance(unsigned bytes) { head_ = (head_ + bytes) & (Capacity - 1); }

    bool present(unsigned offset) const {
        const unsigned slot = (head_ + offset) & (Capacity - 1);
        return present_[slot / 8] & (1u << (slot % 8));
    }

    unsigned find(unsigned offset, unsigned end, bool present) const {
        while (offset < end) {
            const unsigned slot = (head_ + offset) & (Capacity - 1);
            const unsigned span = end - offset < Capacity - slot ? end - offset : Capacity - slot;
            const auto found = ReceiveBitmap::find(present_, Capacity, slot, span, present);
            if (found < span) return offset + found;
            offset += span;
        }
        return end;
    }

    unsigned count(unsigned offset, unsigned end) const {
        unsigned result = 0;
        while (offset < end) {
            const unsigned slot = (head_ + offset) & (Capacity - 1);
            const unsigned span = end - offset < Capacity - slot ? end - offset : Capacity - slot;
            result += ReceiveBitmap::count(present_, Capacity, slot, span);
            offset += span;
        }
        return result;
    }

    void mark(unsigned offset, unsigned count, bool set) {
        while (count) {
            const unsigned slot = (head_ + offset) & (Capacity - 1);
            const unsigned n = count < Capacity - slot ? count : Capacity - slot;
            bitmap(present_, slot, n, set);
            offset += n;
            count -= n;
        }
    }

    void write(unsigned offset, internet::Bytes bytes) {
        unsigned count = unsigned(bytes.size);
        while (count) {
            const unsigned slot = (head_ + offset) & (Capacity - 1);
            const unsigned n = count < Capacity - slot ? count : Capacity - slot;
            memcpy(bytes_ + slot, bytes.data, n);
            offset += n;
            count -= n;
            bytes.data += n;
        }
    }

    void copy(unsigned offset, uint8_t* output, unsigned count) const {
        while (count) {
            const unsigned slot = (head_ + offset) & (Capacity - 1);
            const unsigned n = count < Capacity - slot ? count : Capacity - slot;
            memcpy(output, bytes_ + slot, n);
            offset += n;
            count -= n;
            output += n;
        }
    }

    /// Preserve partial-byte neighbours: they may contain out-of-order data.
    static void bitmap(uint8_t* bits, unsigned slot, unsigned count, bool set) {
        if (slot % 8 && count) {
            const unsigned head = count < 8 - slot % 8 ? count : 8 - slot % 8;
            const unsigned mask = ((1u << head) - 1) << (slot % 8);
            if (set) bits[slot / 8] |= mask;
            else bits[slot / 8] &= ~mask;
            slot += head;
            count -= head;
        }
        const unsigned whole = count / 8;
        if (whole) memset(bits + slot / 8, set ? 0xff : 0, whole);
        slot += whole * 8;
        count %= 8;
        if (count) {
            const unsigned mask = (1u << count) - 1;
            if (set) bits[slot / 8] |= mask;
            else bits[slot / 8] &= ~mask;
        }
    }
};

/** Owner-confined, segmented receive ring. Growth moves only a bounded array of
 * pointers, never queued payload. One extra chunk funds every alignment of the
 * consumed prefix, so consumption can recycle chunks without allocation.
 * Maximum is a credit ceiling, not a per-connection payload preallocation.
 * Presence bits accompany chunks through rotation; released prefixes are cleared
 * before reuse. No pointer into the backing may escape a receive copy operation. */
template <unsigned Maximum = 1048576> class PooledReceiveStorage {
    static constexpr unsigned chunk_bytes = ReceiveChunk::bytes;
    static constexpr unsigned slots = (Maximum + chunk_bytes - 1) / chunk_bytes + 1;
    ReceivePool& pool_;
    ReceiveChunk* chunks_[slots]{};
    unsigned count_{}, first_{}, head_{};

    static ReceivePool& checked_pool(ReceivePool* pool) {
        if (!pool) __builtin_trap();
        return *pool;
    }

    ReceiveChunk& chunk(unsigned offset) const {
        const unsigned index = (first_ + (head_ + offset) / chunk_bytes) % count_;
        return *chunks_[index];
    }

public:
    static constexpr unsigned initial_capacity = 0;
    explicit PooledReceiveStorage(ReceivePool& pool) : pool_(pool) {}
    explicit PooledReceiveStorage(ReceivePool* pool) : pool_(checked_pool(pool)) {}
    ~PooledReceiveStorage() {
        for (unsigned i = 0; i < count_; ++i)
            pool_.give(chunks_[i]);
    }
    PooledReceiveStorage(const PooledReceiveStorage&) = delete;
    PooledReceiveStorage& operator=(const PooledReceiveStorage&) = delete;

    static constexpr unsigned funding_chunks(unsigned bytes) {
        return bytes ? (bytes + chunk_bytes - 1) / chunk_bytes + 1 : 0;
    }

    /// Atomic funding: an unsuccessful request retains the old layout/credit.
    bool reserve(unsigned bytes) {
        if (bytes > Maximum)
            return false;
        const unsigned needed = funding_chunks(bytes);
        if (needed <= count_)
            return true;
        if (needed - count_ > pool_.cached()) {
            pool_.request(needed - count_ - pool_.cached());
            return false;
        }
        ReceiveChunk* ordered[slots];
        for (unsigned i = 0; i < count_; ++i)
            ordered[i] = chunks_[(first_ + i) % count_];
        for (unsigned i = count_; i < needed; ++i) {
            ordered[i] = pool_.take();
            if (!ordered[i]) __builtin_trap(); // Cached count is owner-private.
        }
        memcpy(chunks_, ordered, needed * sizeof(*chunks_));
        count_ = needed;
        first_ = 0;
        return true;
    }

    /// Caller proves the removed extent has no queued bytes or old credit.
    void trim(unsigned bytes) {
        const auto needed = funding_chunks(bytes);
        if (needed >= count_) return;
        ReceiveChunk* ordered[slots];
        for (unsigned i = 0; i < count_; ++i)
            ordered[i] = chunks_[(first_ + i) % count_];
        for (unsigned i = needed; i < count_; ++i)
            pool_.give(ordered[i]);
        memcpy(chunks_, ordered, needed * sizeof(*chunks_));
        count_ = needed;
        first_ = 0;
    }

    void reset() {
        for (unsigned i = 0; i < count_; ++i)
            memset(chunks_[i]->present, 0, sizeof(chunks_[i]->present));
        head_ = first_ = 0;
    }

    void advance(unsigned bytes) {
        while (bytes >= chunk_bytes - head_) {
            bytes -= chunk_bytes - head_;
            memset(chunks_[first_]->present, 0, sizeof(chunks_[first_]->present));
            first_ = (first_ + 1) % count_;
            head_ = 0;
        }
        head_ += bytes;
    }

    bool present(unsigned offset) const {
        const unsigned slot = (head_ + offset) % chunk_bytes;
        return chunk(offset).present[slot / 8] & (1u << (slot % 8));
    }

    unsigned find(unsigned offset, unsigned end, bool present) const {
        while (offset < end) {
            const unsigned slot = (head_ + offset) % chunk_bytes;
            const unsigned span = end - offset < chunk_bytes - slot ? end - offset : chunk_bytes - slot;
            const auto found = ReceiveBitmap::find(chunk(offset).present, chunk_bytes, slot, span, present);
            if (found < span) return offset + found;
            offset += span;
        }
        return end;
    }

    unsigned count(unsigned offset, unsigned end) const {
        unsigned result = 0;
        while (offset < end) {
            const unsigned slot = (head_ + offset) % chunk_bytes;
            const unsigned span = end - offset < chunk_bytes - slot ? end - offset : chunk_bytes - slot;
            result += ReceiveBitmap::count(chunk(offset).present, chunk_bytes, slot, span);
            offset += span;
        }
        return result;
    }

    void mark(unsigned offset, unsigned count, bool set) {
        while (count) {
            const unsigned slot = (head_ + offset) % chunk_bytes;
            const unsigned n = count < chunk_bytes - slot ? count : chunk_bytes - slot;
            InlineReceiveStorage<8>::bitmap(chunk(offset).present, slot, n, set);
            offset += n;
            count -= n;
        }
    }

    void write(unsigned offset, internet::Bytes bytes) {
        unsigned count = unsigned(bytes.size);
        while (count) {
            const unsigned slot = (head_ + offset) % chunk_bytes;
            const unsigned n = count < chunk_bytes - slot ? count : chunk_bytes - slot;
            memcpy(chunk(offset).data + slot, bytes.data, n);
            offset += n;
            count -= n;
            bytes.data += n;
        }
    }

    void copy(unsigned offset, uint8_t* output, unsigned count) const {
        while (count) {
            const unsigned slot = (head_ + offset) % chunk_bytes;
            const unsigned n = count < chunk_bytes - slot ? count : chunk_bytes - slot;
            memcpy(output, chunk(offset).data + slot, n);
            offset += n;
            count -= n;
            output += n;
        }
    }
};
}

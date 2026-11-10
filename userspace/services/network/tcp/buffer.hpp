#pragma once
#include "wire.hpp"
#include "receive_storage.hpp"
#include "../internet/wire.hpp"
#include <string.h>

namespace network::tcp {
/** Owner-confined retained send bytes. Application acceptance appends here;
 * neither wire submission nor a NIC CQE releases storage. Only a validated
 * cumulative ACK advances base. Retransmission copies from the same backing. */
template <unsigned Capacity = 32768> class SendBuffer {
    static_assert(Capacity >= 8 && !(Capacity & (Capacity - 1)) && Capacity < half_space);
    uint8_t bytes_[Capacity]{}, sacked_[Capacity / 8]{};
    uint32_t base_{};
    unsigned count_{};

public:
    void reset(uint32_t sequence) {
        base_ = sequence;
        count_ = 0;
        clear_sacks();
    }

    /** SACK is advisory: it never releases bytes. RTO clears hints to recover
     * from receiver reneging; cumulative ACK is the only reclamation point. */
    void clear_sacks() {
        memset(sacked_, 0, sizeof(sacked_));
    }

    bool sack(Sack block, uint32_t cumulative, uint32_t maximum) {
        if (!after(block.first, base_) || !after(block.first, cumulative) ||
            !before(block.first, block.last) || after(block.last, maximum) ||
            uint32_t(block.last - base_) > count_)
            return false;
        for (auto pos = block.first; pos != block.last; ++pos) {
            const auto slot = pos & (Capacity - 1);
            sacked_[slot / 8] |= 1u << (slot % 8);
        }
        return true;
    }

    bool sacked(uint32_t sequence) const {
        if (uint32_t(sequence - base_) >= count_)
            return false;
        const auto slot = sequence & (Capacity - 1);
        return sacked_[slot / 8] & (1u << (slot % 8));
    }

    uint32_t base() const {
        return base_;
    }

    uint32_t end() const {
        return base_ + count_;
    }

    unsigned size() const {
        return count_;
    }

    unsigned available() const {
        return Capacity - count_;
    }

    unsigned append(internet::Bytes input) {
        const auto count = input.size < available() ? unsigned(input.size) : available();
        for (unsigned i = 0; i < count; ++i)
            bytes_[(end() + i) & (Capacity - 1)] = input.data[i];
        count_ += count;
        return count;
    }

    unsigned copy(uint32_t sequence, uint8_t* output, unsigned capacity) const {
        const uint32_t offset = sequence - base_;
        if (offset > count_)
            return 0;
        const auto count = count_ - offset < capacity ? count_ - offset : capacity;
        for (unsigned i = 0; i < count; ++i)
            output[i] = bytes_[(sequence + i) & (Capacity - 1)];
        return count;
    }

    bool acknowledge(uint32_t sequence) {
        const uint32_t count = sequence - base_;
        if (count > count_)
            return false;
        for (unsigned i = 0; i < count; ++i) {
            const auto slot = (base_ + i) & (Capacity - 1);
            sacked_[slot / 8] &= ~(1u << (slot % 8));
        }
        base_ = sequence;
        count_ -= count;
        return true;
    }
};

/** Owner-confined reassembly over funded storage. First accepted bytes win
 * overlaps; arbitrary sequence values cannot allocate. Grow first reserves all
 * backing, then publishes the larger receive extent. Copy/consume remain split
 * for transactional read offers; neither growth nor consumption moves payload. */
template <unsigned Capacity = 32768, class Storage = InlineReceiveStorage<Capacity>>
class ReceiveBuffer {
    static_assert(Capacity >= 8 && !(Capacity & (Capacity - 1)) && Capacity < half_space);
    static_assert(Storage::initial_capacity <= Capacity);
    Storage storage_;
    uint32_t base_{}, next_{}, fin_{}, extent_{};
    bool have_fin_{}, eof_{};
    uint32_t recent_{};
    unsigned stored_{}, limit_ = Storage::initial_capacity;

    void presence_range(uint32_t sequence, unsigned count, bool set) {
        storage_.mark(uint32_t(sequence - base_), count, set);
    }

public:
    static constexpr unsigned capacity = Capacity;
    static constexpr unsigned funding_chunks(unsigned bytes) {
        return Storage::funding_chunks(bytes);
    }
    ReceiveBuffer() = default;
    explicit ReceiveBuffer(ReceivePool& pool) : storage_(pool) {}
    explicit ReceiveBuffer(ReceivePool* pool) : storage_(pool) {}
    ReceiveBuffer(const ReceiveBuffer&) = delete;
    ReceiveBuffer& operator=(const ReceiveBuffer&) = delete;

    bool reassembling() const {
        return stored_ != size() || (have_fin_ && !eof_);
    }

    void reset(uint32_t sequence) {
        storage_.reset();
        base_ = next_ = extent_ = sequence;
        have_fin_ = eof_ = false;
        stored_ = 0;
    }

    uint32_t next() const {
        return next_ + unsigned(eof_);
    }

    unsigned size() const {
        return uint32_t(next_ - base_);
    }

    unsigned occupied() const { return stored_; }

    unsigned window() const { return eof_ ? 0 : limit_ - size(); }

    /// Connection setup only; never shrink a live peer's advertised right edge.
    bool window_limit(unsigned bytes) {
        if (!bytes || bytes > Capacity || stored_ || have_fin_) return false;
        if (!storage_.reserve(bytes)) return false;
        limit_ = bytes;
        return true;
    }

    /// Fund before publishing; retained OOO bytes and read offers stay in place.
    bool grow(unsigned bytes) {
        if (bytes < limit_ || bytes > Capacity || !storage_.reserve(bytes)) return false;
        limit_ = bytes;
        return true;
    }

    /// Shrink only when both the caller's old wire credit and every queued
    /// out-of-order byte fit. Copy-based read offers remain stable across trim.
    bool shrink(unsigned bytes) {
        if (!bytes || bytes > limit_ || size() > bytes) return false;
        const auto extent = uint32_t(extent_ - base_);
        if (stored_ != size() && bytes < extent && storage_.find(bytes, extent, true) < extent)
            return false;
        limit_ = bytes;
        storage_.trim(bytes);
        return true;
    }

    unsigned window_limit() const { return limit_; }

    bool eof() const {
        return eof_;
    }

    bool insert(uint32_t sequence, internet::Bytes input, bool finish) {
        if (eof_)
            return false;
        bool changed = false;
        // The common ordered stream has no overlapping/out-of-order bytes.
        // Copy bounded physical spans and mark bitmap ranges. Overlaps use
        // word scans to copy only missing spans, retaining first-arrival bytes.
        const bool ordered = input.size && sequence == next_ && stored_ == size() &&
                             input.size <= window() &&
                             (!have_fin_ || before_equal(sequence + uint32_t(input.size), fin_));
        if (ordered) {
            const unsigned count = unsigned(input.size);
            storage_.write(uint32_t(sequence - base_), input);
            presence_range(sequence, count, true);
            stored_ += count;
            next_ += count;
            extent_ = next_;
            recent_ = next_ - 1;
            changed = true;
        }
        if (!ordered && input.size) {
            size_t skip = before(sequence, base_) ? uint32_t(base_ - sequence) : 0;
            unsigned offset = skip ? 0 : uint32_t(sequence - base_);
            unsigned bound = have_fin_ ? uint32_t(fin_ - base_) : limit_;
            if (skip < input.size && offset < bound) {
                const auto length = input.size - skip < bound - offset
                                        ? unsigned(input.size - skip) : bound - offset;
                const unsigned end = offset + length;
                while (offset < end) {
                    const auto first = storage_.find(offset, end, false);
                    const auto last = storage_.find(first, end, true);
                    if (first == end) break;
                    storage_.write(first, {input.data + skip + first - offset, last - first});
                    storage_.mark(first, last - first, true);
                    stored_ += last - first;
                    recent_ = base_ + last - 1;
                    if (after(base_ + last, extent_)) extent_ = base_ + last;
                    changed = true;
                    skip += last - offset;
                    offset = last;
                }
            }
        }
        const uint32_t end = sequence + uint32_t(input.size);
        if (finish && !have_fin_ && in_window(end, next_, window())) {
            have_fin_ = true;
            fin_ = end;
            // A later-arriving FIN can cut off previously queued out-of-order
            // data. Discard that suffix; it must never appear in SACK reports.
            if (before(end, extent_)) {
                stored_ -= storage_.count(uint32_t(end - base_), uint32_t(extent_ - base_));
                presence_range(end, uint32_t(extent_ - end), false);
                extent_ = end;
            }
            changed = true;
        }
        const auto bound = have_fin_ ? uint32_t(fin_ - base_) : uint32_t(extent_ - base_);
        next_ = base_ + storage_.find(size(), bound, false);
        if (have_fin_ && next_ == fin_)
            eof_ = true;
        return changed;
    }

    /** Report received blocks above the cumulative ACK, most recent first.
     * No DSACK in this profile. A byte bitmap bounds both storage and work. */
    unsigned sacks(Sack* output, unsigned capacity) const {
        if (eof_ || stored_ == size())
            return 0;
        unsigned count = 0;
        const unsigned extent = uint32_t(extent_ - base_);
        for (unsigned offset = size(); offset < extent;) {
            offset = storage_.find(offset, extent, true);
            if (offset == extent) break;
            const uint32_t first = base_ + offset;
            offset = storage_.find(offset, extent, false);
            const Sack block{first, base_ + offset};
            if (in_window(recent_, first, block.last - first)) {
                if (capacity) {
                    const unsigned end = count < capacity ? count++ : capacity - 1;
                    for (unsigned i = end; i; --i)
                        output[i] = output[i - 1];
                    output[0] = block;
                }
            } else if (count < capacity)
                output[count++] = block;
        }
        return count;
    }

    unsigned copy(uint8_t* output, unsigned capacity) const {
        const auto count = size() < capacity ? size() : capacity;
        if (count)
            storage_.copy(0, output, count);
        return count;
    }

    bool consume(unsigned count) {
        if (count > size())
            return false;
        presence_range(base_, count, false);
        storage_.advance(count);
        base_ += count;
        stored_ -= count;
        if (!stored_) extent_ = base_;
        return true;
    }
};
}

#pragma once
#include "wire.hpp"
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

/** Fixed-window reassembly with prepaid byte/bitmap storage. First accepted
 * bytes win overlaps. Holes, duplicate fragments and arbitrary sequence values
 * cannot allocate. The advertised right edge advances only with application
 * consumption, not out-of-order arrival. FIN is retained until holes close. */
template <unsigned Capacity = 32768> class ReceiveBuffer {
    static_assert(Capacity >= 8 && !(Capacity & (Capacity - 1)) && Capacity <= 65536);
    uint8_t bytes_[Capacity]{}, present_[Capacity / 8]{};
    uint32_t base_{}, next_{}, fin_{};
    bool have_fin_{}, eof_{};
    uint32_t recent_{};
    unsigned stored_{}, limit_ = Capacity;

    bool present(uint32_t sequence) const {
        const auto slot = sequence & (Capacity - 1);
        return present_[slot / 8] & (1u << (slot % 8));
    }

    // Update a contiguous physical portion of the bitmap. Preserve the bits
    // beside partial bytes; neighbouring out-of-order bytes may still occupy them.
    void presence_span(unsigned slot, unsigned count, bool set) {
        if (slot % 8 && count) {
            const unsigned head = count < 8 - slot % 8 ? count : 8 - slot % 8;
            const unsigned mask = ((1u << head) - 1) << (slot % 8);
            if (set)
                present_[slot / 8] |= mask;
            else
                present_[slot / 8] &= ~mask;
            slot += head;
            count -= head;
        }
        const unsigned whole = count / 8;
        if (whole)
            memset(present_ + slot / 8, set ? 0xff : 0, whole);
        slot += whole * 8;
        count %= 8;
        if (count) {
            const unsigned mask = (1u << count) - 1;
            if (set)
                present_[slot / 8] |= mask;
            else
                present_[slot / 8] &= ~mask;
        }
    }

    void presence_range(uint32_t sequence, unsigned count, bool set) {
        const unsigned slot = sequence & (Capacity - 1);
        const unsigned first = count < Capacity - slot ? count : Capacity - slot;
        presence_span(slot, first, set);
        presence_span(0, count - first, set);
    }

public:
    static constexpr unsigned capacity = Capacity;

    bool reassembling() const {
        return stored_ != size() || (have_fin_ && !eof_);
    }

    void reset(uint32_t sequence) {
        memset(present_, 0, sizeof(present_));
        base_ = next_ = sequence;
        have_fin_ = eof_ = false;
        stored_ = 0;
    }

    uint32_t next() const {
        return next_ + unsigned(eof_);
    }

    unsigned size() const {
        return uint32_t(next_ - base_);
    }

    unsigned window() const { return eof_ ? 0 : limit_ - size(); }

    /// Connection setup only; never shrink a live peer's advertised right edge.
    bool window_limit(unsigned bytes) {
        if (!bytes || bytes > Capacity || stored_ || have_fin_) return false;
        limit_ = bytes;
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
        // Move its payload in at most two libc copies and mark bitmap ranges,
        // retaining the first-arrival byte path for overlap/reassembly cases.
        const bool ordered = input.size && sequence == next_ && stored_ == size() &&
                             input.size <= window() &&
                             (!have_fin_ || before_equal(sequence + uint32_t(input.size), fin_));
        if (ordered) {
            const unsigned slot = sequence & (Capacity - 1);
            const unsigned count = unsigned(input.size);
            const unsigned first = count < Capacity - slot ? count : Capacity - slot;
            memcpy(bytes_ + slot, input.data, first);
            if (count > first)
                memcpy(bytes_, input.data + first, count - first);
            presence_range(sequence, count, true);
            stored_ += count;
            next_ += count;
            recent_ = next_ - 1;
            changed = true;
        }
        for (size_t i = 0; !ordered && i < input.size; ++i) {
            const uint32_t pos = sequence + uint32_t(i);
            if (!in_window(pos, base_, limit_) || (have_fin_ && !before(pos, fin_)))
                continue;
            const auto slot = pos & (Capacity - 1);
            if (!present(pos)) {
                bytes_[slot] = input.data[i];
                present_[slot / 8] |= 1u << (slot % 8);
                changed = true;
                recent_ = pos;
                ++stored_;
            }
        }
        const uint32_t end = sequence + uint32_t(input.size);
        if (finish && !have_fin_ && in_window(end, next_, window())) {
            have_fin_ = true;
            fin_ = end;
            // A later-arriving FIN can cut off previously queued out-of-order
            // data. Discard that suffix; it must never appear in SACK reports.
            for (uint32_t i = end - base_; i < limit_; ++i) {
                const auto slot = (base_ + i) & (Capacity - 1);
                if (present(base_ + i)) {
                    present_[slot / 8] &= ~(1u << (slot % 8));
                    --stored_;
                }
            }
            changed = true;
        }
        while (uint32_t(next_ - base_) < limit_ && present(next_) &&
               (!have_fin_ || next_ != fin_))
            ++next_;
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
        for (uint32_t offset = size(); offset < limit_;) {
            if (!present(base_ + offset)) {
                ++offset;
                continue;
            }
            const uint32_t first = base_ + offset;
            do {
                ++offset;
            } while (offset < limit_ && present(base_ + offset));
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
        const unsigned slot = base_ & (Capacity - 1);
        const unsigned first = count < Capacity - slot ? count : Capacity - slot;
        if (first)
            memcpy(output, bytes_ + slot, first);
        if (count > first)
            memcpy(output + first, bytes_, count - first);
        return count;
    }

    bool consume(unsigned count) {
        if (count > size())
            return false;
        presence_range(base_, count, false);
        base_ += count;
        stored_ -= count;
        return true;
    }
};
}

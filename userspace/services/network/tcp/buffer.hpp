// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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
        const unsigned slot = end() & (Capacity - 1);
        const unsigned first = count < Capacity - slot ? count : Capacity - slot;
        if (first)
            memcpy(bytes_ + slot, input.data, first);
        if (count > first)
            memcpy(bytes_, input.data + first, count - first);
        count_ += count;
        return count;
    }

    unsigned copy(uint32_t sequence, uint8_t* output, unsigned capacity) const {
        const uint32_t offset = sequence - base_;
        if (offset > count_)
            return 0;
        const auto count = count_ - offset < capacity ? count_ - offset : capacity;
        const unsigned slot = sequence & (Capacity - 1);
        const unsigned first = count < Capacity - slot ? count : Capacity - slot;
        if (first)
            memcpy(output, bytes_ + slot, first);
        if (count > first)
            memcpy(output + first, bytes_, count - first);
        return count;
    }

    bool acknowledge(uint32_t sequence) {
        const uint32_t count = sequence - base_;
        if (count > count_)
            return false;
        const unsigned slot = base_ & (Capacity - 1);
        const unsigned first = count < Capacity - slot ? count : Capacity - slot;
        InlineReceiveStorage<Capacity>::bitmap(sacked_, slot, first, false);
        InlineReceiveStorage<Capacity>::bitmap(sacked_, 0, count - first, false);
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
    // Cache the four most recently reported contiguous out-of-order blocks.
    // The presence bitmap remains authoritative when older blocks fall out.
    Sack reports_[4]{};
    unsigned reports_count_{};
    unsigned stored_{}, limit_ = Storage::initial_capacity;

    void presence_range(uint32_t sequence, unsigned count, bool set) {
        storage_.mark(uint32_t(sequence - base_), count, set);
    }

    void update_reports(uint32_t first, uint32_t last) {
        if (stored_ == size()) {
            reports_count_ = 0;
            return;
        }
        unsigned kept = 0;
        for (unsigned i = 0; i < reports_count_; ++i) {
            auto r = reports_[i];
            if (!after(r.first, next_) || !before(r.first, extent_))
                continue;
            if (after(r.last, extent_))
                r.last = extent_;
            reports_[kept++] = r;
        }
        reports_count_ = kept;
        if (first == last || !after(first, next_) || !before(first, extent_))
            return;
        if (after(last, extent_))
            last = extent_;
        // A continuous accepted segment joins every cached block it touches.
        // In the usual case that extends the previous block in constant time.
        for (unsigned i = 0; i < kept; ++i) {
            const auto r = reports_[i];
            if (before(last, r.first) || after(first, r.last))
                continue;
            if (before(r.first, first))
                first = r.first;
            if (after(r.last, last))
                last = r.last;
        }
        // A neighbor may have been evicted from the bounded reporting history.
        // Recover its full extent before describing this block to the peer.
        while (first != next_ && storage_.present(uint32_t(first - base_ - 1)))
            --first;
        last = base_ + storage_.find(uint32_t(last - base_), uint32_t(extent_ - base_), false);
        Sack next[4]{{first, last}};
        unsigned n = 1;
        for (unsigned i = 0; i < kept && n < 4; ++i) {
            const auto r = reports_[i];
            if (before(r.last, first) || after(r.first, last))
                next[n++] = r;
        }
        memcpy(reports_, next, n * sizeof(Sack));
        reports_count_ = n;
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
        stored_ = reports_count_ = 0;
    }

    uint32_t next() const {
        return next_ + unsigned(eof_);
    }

    unsigned size() const {
        return uint32_t(next_ - base_);
    }

    unsigned occupied() const {
        return stored_;
    }

    unsigned window() const {
        return eof_ ? 0 : limit_ - size();
    }

    /// Connection setup only; never shrink a live peer's advertised right edge.
    bool window_limit(unsigned bytes) {
        if (!bytes || bytes > Capacity || stored_ || have_fin_)
            return false;
        if (!storage_.reserve(bytes))
            return false;
        limit_ = bytes;
        return true;
    }

    /// Fund before publishing; retained OOO bytes and read offers stay in place.
    bool grow(unsigned bytes) {
        if (bytes < limit_ || bytes > Capacity || !storage_.reserve(bytes))
            return false;
        limit_ = bytes;
        return true;
    }

    /// Shrink only when both the caller's old wire credit and every queued
    /// out-of-order byte fit. Copy-based read offers remain stable across trim.
    bool shrink(unsigned bytes) {
        if (!bytes || bytes > limit_ || size() > bytes)
            return false;
        const auto extent = uint32_t(extent_ - base_);
        if (stored_ != size() && bytes < extent && storage_.find(bytes, extent, true) < extent)
            return false;
        limit_ = bytes;
        storage_.trim(bytes);
        return true;
    }

    // After FIN has become contiguous and the reader consumed its final byte,
    // duplicate FINs need only sequence state. Retain that state and the
    // configured size for getsockopt while returning the private chunk backing.
    // Final close can also retire an empty buffer once new payload is refused.
    void retire_empty_storage() {
        if (!stored_)
            storage_.trim(0);
    }

    unsigned window_limit() const {
        return limit_;
    }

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

            changed = true;
        }
        if (!ordered && input.size) {
            size_t skip = before(sequence, base_) ? uint32_t(base_ - sequence) : 0;
            unsigned offset = skip ? 0 : uint32_t(sequence - base_);
            unsigned bound = have_fin_ ? uint32_t(fin_ - base_) : limit_;
            if (skip < input.size && offset < bound) {
                const auto length = input.size - skip < bound - offset ? unsigned(input.size - skip)
                                                                       : bound - offset;
                const unsigned end = offset + length;
                while (offset < end) {
                    const auto first = storage_.find(offset, end, false);
                    const auto last = storage_.find(first, end, true);
                    if (first == end)
                        break;
                    storage_.write(first, {input.data + skip + first - offset, last - first});
                    storage_.mark(first, last - first, true);
                    stored_ += last - first;

                    if (after(base_ + last, extent_))
                        extent_ = base_ + last;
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
        if (stored_ != size() || reports_count_) {
            // Record only bytes admitted inside the funded receive extent.
            const uint32_t first = before(sequence, base_) ? base_ : sequence;
            const uint32_t admitted_end = after(end, extent_) ? extent_ : end;
            update_reports(first, changed && before(first, admitted_end) ? admitted_end : first);
        }
        if (have_fin_ && next_ == fin_)
            eof_ = true;
        return changed;
    }

    /** Report received blocks above the cumulative ACK, most recent first.
     * No DSACK in this profile. A byte bitmap bounds both storage and work. */
    unsigned sacks(Sack* output, unsigned capacity) const {
        if (!capacity || eof_ || stored_ == size())
            return 0;
        unsigned count = 0, reported = 0;
        for (; count < reports_count_ && count < capacity; ++count) {
            output[count] = reports_[count];
            reported += output[count].last - output[count].first;
        }
        if (count == capacity || reported == stored_ - size())
            return count;
        // Recover older blocks only if the option has space for another one.
        const unsigned extent = uint32_t(extent_ - base_);
        for (unsigned offset = size(); offset < extent && count < capacity;) {
            offset = storage_.find(offset, extent, true);
            if (offset == extent)
                break;
            const uint32_t first = base_ + offset;
            offset = storage_.find(offset, extent, false);
            bool known = false;
            for (unsigned i = 0; i < reports_count_; ++i)
                known |= reports_[i].first == first;
            if (!known)
                output[count++] = {first, base_ + offset};
        }
        return count;
    }

    unsigned copy(uint8_t* output, unsigned capacity, unsigned offset = 0) const {
        const unsigned available = offset < size() ? size() - offset : 0;
        const auto count = available < capacity ? available : capacity;
        if (count)
            storage_.copy(offset, output, count);
        return count;
    }

    bool consume(unsigned count) {
        if (count > size())
            return false;
        presence_range(base_, count, false);
        storage_.advance(count);
        base_ += count;
        stored_ -= count;
        if (!stored_)
            extent_ = base_;
        return true;
    }
};
}

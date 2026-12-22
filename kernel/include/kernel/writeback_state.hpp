// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/heap.hpp>
#include <kernel/object_index.hpp>
#include <stdint.h>
#include <new>

namespace kernel::cache {
/** Physical-page dependency union. The inode owner serializes mutation in
 * sleepable context. Failed range admission requests a complete mount drain.
 * @see [Synchronization contracts](filesystem-sync.md)
 */
struct SyncRanges {
    struct Range {
        uint64_t first; ///< First absolute physical cache-page index.
        uint64_t count; ///< Number of pages in this half-open range.
    };

    SyncRanges() = default;
    SyncRanges(const SyncRanges&) = delete;
    SyncRanges& operator=(const SyncRanges&) = delete;

    ~SyncRanges() {
        clear();
    }

    size_t count() const {
        return ranges_.count();
    }

    bool needs_full_sync() const {
        return untracked_;
    }

    void require_full_sync() {
        untracked_ = true;
    }

    const Range* first() const {
        return range(ranges_.lower_bound(0));
    }

    const Range* next(const Range& previous) const {
        return range(ranges_.lower_bound(previous.first + 1));
    }

    /// Reset after successful persistence, or before admitting any publications.
    void clear() {
        while (auto* node = ranges_.lower_bound(0))
            erase(*static_cast<Entry*>(node->object));
        untracked_ = false;
    }

    void add(uint64_t first, uint64_t count) {
        if (!count || untracked_)
            return;
        if (count > UINT64_MAX - first) {
            require_full_sync();
            return;
        }
        auto end = first + count;
        // The predecessor may overlap or adjoin the new beginning. Otherwise
        // only a successor can be merged. Reuse an existing record if possible.
        auto* node = ranges_.floor(first);
        const auto* previous = range(node);
        if (previous && end <= previous->first + previous->count)
            return; // Packed inode records and bitmaps are often redirtied.
        if (!previous || previous->first + previous->count < first)
            node = ranges_.lower_bound(first);
        Entry* owner;
        if (node && node->key <= end) {
            owner = static_cast<Entry*>(node->object);
            ranges_.remove(*node);
            if (owner->range.first < first)
                first = owner->range.first;
            const auto old_end = owner->range.first + owner->range.count;
            if (old_end > end)
                end = old_end;
        } else if (!inline_used_) {
            owner = &inline_;
            inline_used_ = true;
        } else {
            auto* storage = memory::allocate(sizeof(Entry), alignof(Entry));
            if (!storage) {
                require_full_sync();
                return;
            }
            owner = new (storage) Entry;
        }
        while (auto* successor = ranges_.lower_bound(first)) {
            if (successor->key > end)
                break;
            auto& entry = *static_cast<Entry*>(successor->object);
            const auto old_end = entry.range.first + entry.range.count;
            if (old_end > end)
                end = old_end;
            erase(entry);
        }
        owner->range = {first, end - first};
        ranges_.insert(owner->node, first, owner);
    }

private:
    struct Entry {
        ObjectNode node;
        Range range{};
    };

    static const Range* range(const ObjectNode* node) {
        return node ? &static_cast<const Entry*>(node->object)->range : nullptr;
    }

    void erase(Entry& entry) {
        ranges_.remove(entry.node);
        if (&entry == &inline_)
            inline_used_ = false;
        else {
            entry.~Entry();
            memory::deallocate(&entry);
        }
    }

    ObjectIndex ranges_;
    Entry inline_;
    bool inline_used_ = false;
    bool untracked_ = false;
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

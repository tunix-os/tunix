// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/ext2.hpp>
#include <new>

namespace kernel::ext2 {
/**
 * One stable sleepable mutex per allocation group, funded a page at a time.
 * The mount owns the pointer table. First touches of unrelated pages never
 * share a lock. First touches of the same page converge on its CAS winner.
 * Published locks stay alive until all filesystem sessions have drained.
 */
template <class Mutex, size_t PageBytes> class GroupLocks {
    static constexpr size_t per_page = PageBytes / sizeof(Mutex);
    static_assert(per_page);

    struct Page {
        Mutex locks[per_page];
    };

    Page** pages_ = nullptr;
    size_t count_ = 0;

    static void release(Page* p) {
        if (p) {
            p->~Page();
            detail::deallocate(p);
        }
    }

public:
    GroupLocks() = default;
    GroupLocks(const GroupLocks&) = delete;
    GroupLocks& operator=(const GroupLocks&) = delete;

    ~GroupLocks() {
        for (size_t i = 0; i < count_; ++i)
            release(pages_[i]);
        detail::deallocate(pages_);
    }

    /// Prepare the table once at mount admission, before sharing this object.
    bool prepare(unsigned groups) {
        if (!groups || pages_)
            return false;
        const auto count = 1 + (groups - 1) / per_page;
        pages_ = static_cast<Page**>(detail::allocate(count * sizeof(Page*), alignof(Page*)));
        if (!pages_)
            return false;
        __builtin_memset(pages_, 0, count * sizeof(Page*));
        count_ = count;
        return true;
    }

    /// GroupLeases has checked the index. Return null on allocation failure.
    Mutex* get(unsigned group) {
        auto& slot = pages_[group / per_page];
        auto* page = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
        if (!page) {
            auto* storage = detail::allocate(sizeof(Page), alignof(Page));
            if (!storage)
                return nullptr;
            auto* fresh = new (storage) Page{};
            if (__atomic_compare_exchange_n(&slot, &page, fresh, false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
                page = fresh;
            else
                release(fresh);
        }
        return &page->locks[group % per_page];
    }

    /// A held lock has already paid for its page. Release never allocates.
    void unlock(unsigned group) {
        auto* page = __atomic_load_n(&pages_[group / per_page], __ATOMIC_ACQUIRE);
        page->locks[group % per_page].unlock();
    }
};

/** Restartable ordered group leases. A lower, previously unheld group is recorded
 * for the next attempt and never acquired out of order. The caller discards the
 * unpublished edit, drops all leases, then replays with the expanded sorted set.
 * Inode locks precede these leases; no inode lock may be acquired from a group.
 */
class GroupLeases {
public:
    struct Locks {
        void* context;
        long (*lock)(void*, unsigned); ///< 0, -EINTR or -ENOMEM before taking ownership.
        void (*unlock)(void*, unsigned);
    };

    GroupLeases(unsigned groups, Locks locks) : locks_(locks), groups_(groups) {}

    ~GroupLeases() {
        release();
        if (wanted_ != initial_)
            detail::deallocate(wanted_);
    }

    GroupLeases(const GroupLeases&) = delete;
    GroupLeases& operator=(const GroupLeases&) = delete;

    long begin() {
        release();
        restart_ = false;
        if (pending_ != UINT32_MAX) {
            if (!grow())
                return -TU_ENOMEM;
            insert(lower_bound(pending_), pending_);
            pending_ = UINT32_MAX;
        }
        for (unsigned i = 0; i < used_; ++i) {
            if (auto e = locks_.lock(locks_.context, wanted_[i].group)) {
                release();
                return e;
            }
            wanted_[i].held = true;
            last_ = wanted_[i].group;
            any_ = true;
        }
        return 0;
    }

    long require(unsigned group) {
        if (group >= groups_)
            return -TU_EIO;
        const auto first = lower_bound(group);
        if (first == used_ || wanted_[first].group != group) {
            if (used_ == capacity_) {
                // Grow before reacquiring the saved leases on the next attempt.
                pending_ = group;
                restart_ = true;
                return -TU_EAGAIN;
            }
            insert(first, group);
        }
        if (wanted_[first].held)
            return 0;
        if (any_ && group < last_) {
            restart_ = true;
            return -TU_EAGAIN;
        }
        if (auto e = locks_.lock(locks_.context, group))
            return e;
        wanted_[first].held = true;
        last_ = group;
        any_ = true;
        return 0;
    }

    /// A completed bounded edit starts the next edit with no historical leases.
    void reset() {
        release();
        used_ = 0;
        pending_ = UINT32_MAX;
        restart_ = false;
    }

    bool restart() const {
        return restart_;
    }

    void release() {
        for (unsigned i = used_; i--;)
            if (wanted_[i].held) {
                locks_.unlock(locks_.context, wanted_[i].group);
                wanted_[i].held = false;
            }
        any_ = false;
    }

private:
    Locks locks_;
    const unsigned groups_;

    struct Entry {
        unsigned group;
        bool held;
    };

    Entry initial_[8]{};
    Entry* wanted_ = initial_;
    unsigned used_ = 0, capacity_ = sizeof(initial_) / sizeof(initial_[0]);
    unsigned pending_ = UINT32_MAX;
    unsigned last_ = 0;
    bool any_ = false, restart_ = false;

    unsigned lower_bound(unsigned group) const {
        unsigned first = 0, end = used_;
        while (first < end) {
            const auto mid = first + (end - first) / 2;
            if (wanted_[mid].group < group)
                first = mid + 1;
            else
                end = mid;
        }
        return first;
    }

    void insert(unsigned slot, unsigned group) {
        for (unsigned i = used_; i > slot; --i)
            wanted_[i] = wanted_[i - 1];
        wanted_[slot] = {group, false};
        ++used_;
    }

    bool grow() {
        const unsigned count =
            capacity_ + (groups_ - capacity_ < capacity_ ? groups_ - capacity_ : capacity_);
        auto* storage =
            static_cast<Entry*>(detail::allocate(sizeof(Entry) * count, alignof(Entry)));
        if (!storage)
            return false;
        __builtin_memcpy(storage, wanted_, used_ * sizeof(Entry));
        if (wanted_ != initial_)
            detail::deallocate(wanted_);
        wanted_ = storage;
        capacity_ = count;
        return true;
    }
};
}

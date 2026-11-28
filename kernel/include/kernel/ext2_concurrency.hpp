#pragma once
#include <kernel/ext2.hpp>

namespace kernel::ext2 {
/** Restartable ordered group leases. A lower, previously unheld group is recorded
 * for the next attempt and never acquired out of order. The caller discards the
 * unpublished edit, drops all leases, then replays with the expanded sorted set.
 * Inode locks precede these leases; no inode lock may be acquired from a group.
 */
class GroupLeases {
public:
    struct Locks {
        void* context;
        bool (*lock)(void*, unsigned);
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
            if (!locks_.lock(locks_.context, wanted_[i].group)) {
                release();
                return -TU_EINTR;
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
        if (!locks_.lock(locks_.context, group))
            return -TU_EINTR;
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
        const unsigned count = capacity_ + (groups_ - capacity_ < capacity_
                                                ? groups_ - capacity_ : capacity_);
        auto* storage = static_cast<Entry*>(detail::allocate(sizeof(Entry) * count, alignof(Entry)));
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

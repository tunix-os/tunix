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

    explicit GroupLeases(Locks locks) : locks_(locks) {}

    ~GroupLeases() {
        release();
    }

    GroupLeases(const GroupLeases&) = delete;
    GroupLeases& operator=(const GroupLeases&) = delete;

    long begin() {
        release();
        restart_ = false;
        for (unsigned i = 0; i < group_limit; ++i)
            if (wanted_[i]) {
                if (!locks_.lock(locks_.context, i)) {
                    release();
                    return -TU_EINTR;
                }
                held_[i] = true;
                last_ = i;
                any_ = true;
            }
        return 0;
    }

    long require(unsigned group) {
        if (group >= group_limit)
            return -TU_EIO;
        if (held_[group])
            return 0;
        wanted_[group] = true;
        if (any_ && group < last_) {
            restart_ = true;
            return -TU_EAGAIN;
        }
        if (!locks_.lock(locks_.context, group))
            return -TU_EINTR;
        held_[group] = true;
        last_ = group;
        any_ = true;
        return 0;
    }

    /// A completed bounded edit starts the next edit with no historical leases.
    void reset() {
        release();
        for (auto& wanted : wanted_)
            wanted = false;
        restart_ = false;
    }

    bool restart() const {
        return restart_;
    }

    void release() {
        for (unsigned i = group_limit; i--;)
            if (held_[i]) {
                locks_.unlock(locks_.context, i);
                held_[i] = false;
            }
        any_ = false;
    }

private:
    Locks locks_;
    bool wanted_[group_limit]{}, held_[group_limit]{};
    unsigned last_ = 0;
    bool any_ = false, restart_ = false;
};
}

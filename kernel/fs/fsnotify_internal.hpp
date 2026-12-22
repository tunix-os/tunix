// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/fsnotify.hpp>
#include <kernel/wait.hpp>
#include <kernel/debug.hpp>

namespace kernel::vfs::fsnotify {
struct Event {
    uint32_t mask;
    uint32_t cookie = 0;
    const char* name = nullptr;
    bool unlinked = false; ///< File activity through a removed name.
    bool final = false;    ///< Observer must unlink even if the mask does not match.
};

/** An observer owns its mark. Node and mount links are weak so neither
 * unmount nor orphan recovery waits for a monitoring process. The inode
 * stripe serializes delivery with destruction. A callback may remove and
 * free its own mark, and must never reacquire a stripe or enter the VFS. */
struct Mark {
    Node* node;
    void* observer;
    void (*deliver)(Mark&, const Event&);
    uint32_t mask;
    uint64_t epoch;        ///< Backing publication lifetime, independent of namespace aliases.
    Mark* next;            ///< Other observers on this inode, under its stripe.
    Mark** previous;       ///< Link pointing to this mark, or the inode's list head.
    Mark* mount_next;      ///< Per-backing chain used to drain a detached generation.
    Mark** mount_previous; ///< Protected by the backing lock, including after detachment.
};

class Guard {
public:
    explicit Guard(thread::Mutex& gate) : gate_(gate) {
        if (!gate_.lock())
            debug::panic("fsnotify", "invalid execution context");
    }

    ~Guard() {
        gate_.unlock();
    }

    Guard(const Guard&) = delete;

private:
    thread::Mutex& gate_;
};

/// Caller holds the stripe for every operation on a mark. The integer key
/// permits locking before revalidating a weak membership from an observer.
thread::Mutex& stripe(uintptr_t key);
void attach(Node&, Mark&);
void detach(Mark&);
void update(Mark&, uint32_t mask);

inline uint64_t epoch(const Mount& mount) {
    return __atomic_load_n(&mount.notification_epoch, __ATOMIC_ACQUIRE);
}
}

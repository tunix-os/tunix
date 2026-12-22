// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::vfs {
struct Dentry;
struct Node;
struct Mount;
struct MountView;

/**
 * A pin is acquired only from an existing owner or under the lock protecting
 * publication. Atomic reference counts do not make an unpinned pointer safe.
 */
void retain(Dentry&);
void release(Dentry*);
void retain(Node&);
void release(Node*);
void retain(Mount&);
void release(Mount*);
void retain(MountView&);
void release(MountView*);

/**
 * A path owns its dentry and optional explicit mount view, keeping the inode,
 * ancestry, attachment and backing filesystem alive independently.
 * Copy under the publisher's lock; drop displaced paths after unlocking because
 * the final release can reclaim backend storage. Only whole-filesystem roots may be attached; bind subtrees are unsupported.
 *
 * Owning location value: the same dentry in two views is not the same location.
 * Copy to retain ownership, move to transfer it, and use adopt only when handing
 * in an already-owned dentry pin. Raw accessors borrow for the Path lifetime.
 * @see [Subsystem contract](mount-namespaces.md)
 */
class Path {
public:
    constexpr Path() = default;
    explicit Path(Dentry* entry); ///< Legacy boot topology; no explicit view.
    // Scoped paths keep the attachment independent of filesystem/dentry identity.
    // The entry must belong to the view's backing filesystem.
    Path(MountView&, Dentry* entry);
    Path(const Path&);
    Path(Path&&);
    ~Path();
    Path& operator=(const Path&);
    Path& operator=(Path&&);
    void swap(Path&);
    void reset();
    static Path adopt(Dentry*);
    static Path adopt(MountView&, Dentry*); ///< Adopt entry ownership; retain the view.
    Path within(Dentry*) const;             ///< Same attachment, e.g. an owning child lookup.

    MountView* view() const {
        return view_;
    }

    bool same_location(const Path& other) const {
        return entry_ == other.entry_ && view_ == other.view_;
    }

    Dentry* get() const {
        return entry_;
    }

    Dentry* operator->() const {
        return entry_;
    }

    Dentry& operator*() const {
        return *entry_;
    }

    explicit operator bool() const {
        return entry_ != nullptr;
    }

private:
    friend void release(MountView*);
    Dentry* entry_ = nullptr;
    MountView* view_ = nullptr;
};
}

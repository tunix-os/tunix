// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs_nodes.hpp>

namespace kernel::vfs {
struct MountNamespace;

/// Consume a publication pin returned by remove/drain outside the topology
/// transaction. Drains any watches detached with the last published view.
void release_publication(MountView*);

// Attachment index for one namespace. This layer owns publication pins, not
// filesystem contents. It deliberately has no allocator or backend callbacks.
// MountNamespace supplies its local topology lock. NamespaceRead pins selected
// and original-FD trees and keeps backing ancestry stable after releasing global
// admission. NamespaceWrite serializes edits and cross-view cover accounting.
// Remove transfers the publication pin for release after unlocking. Empty the
// table before destroying it: final backend reclamation must never occur inside
// a topology transaction. Views have one publication lifetime, even after detach.
class MountTopology {
public:
    explicit MountTopology(MountNamespace* owner = nullptr) : owner_(owner) {}

    ~MountTopology();
    MountTopology(const MountTopology&) = delete;
    MountTopology& operator=(const MountTopology&) = delete;

    /// Borrow the parent-before-child publication list under the topology lease.
    MountView* first() const {
        return root_;
    }

    /// Borrow the first published view with backing address >= key under
    /// the topology lease. Pin the view before dropping that lease for IO.
    MountView* view_by_backing_at_least(uintptr_t key) const;
    Mount* backing_at_least(uintptr_t) const;
    Mount* backing_at_most(uintptr_t) const;

    bool leaf(const MountView&) const;
    bool can_advance(unsigned changes) const;
    long touch();
    MountView* drain(); // Transfers all publication pins in a retirement list.
    long insert(MountView&);
    long remove(MountView&, MountView*& retired, bool final_retirement = false);
    bool contains(const MountView*) const;

    unsigned size() const {
        return count_;
    }

    uint64_t revision() const {
        return __atomic_load_n(&revision_, __ATOMIC_ACQUIRE);
    }

    /// Borrowed under global publication admission. Legacy tables have no owner.
    MountNamespace* owner() const {
        return owner_;
    }

    Path root() const;

    /// A worker selected a directory as the absolute path boundary.
    bool rooted() const {
        return root_ && root_->directory_root;
    }

    bool may_cover_child(const Path& parent, uint64_t inode) const;
    Path cross(const Path&) const;
    Path parent(const Path&) const;
    Path visible(const Path&) const; // Covered name for a published mount root.
    /// Check visible ancestry under the topology and backing ancestry leases.
    /// visible_only rejects hidden or unlinked pre-existing directory pins.
    bool beneath(const Path& boundary, const Path& target, bool visible_only = false) const;

private:
    ObjectIndex identities_, covers_, covered_inodes_, backings_;
    MountNamespace* const owner_;
    MountView *root_ = nullptr, *tail_ = nullptr;
    unsigned count_ = 0;
    uint64_t revision_ = 1;
    void advance();
    MountView* covering(const Path&) const;
};

// Relative descriptor walks retain the original published attachment tree.
// Global admission or the pinned original namespace lease protects publication.
// Once detached, a view cannot discover replacement mounts or escape its root.
Path cross_published(const Path&);
Path parent_published(const Path&);

// Topology publication in any view protects the shared directory entry from
// unlink/rename. Caller holds the ancestry lease, just as for legacy mounts.
bool mountpoint(const Dentry&);
}

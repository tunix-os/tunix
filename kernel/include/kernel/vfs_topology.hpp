#pragma once
#include <kernel/vfs_nodes.hpp>

namespace kernel::vfs {
// Attachment index for one namespace. This layer owns publication pins, not
// filesystem contents. It deliberately has no allocator or backend callbacks.
// The containing namespace will supply its own topology lock; during migration
// callers serialize edits with NamespaceWrite and walks with NamespaceRead.
// Remove transfers the publication pin for release after unlocking. Empty the
// table before destroying it: final backend reclamation must never occur inside
// a topology transaction. Views have one publication lifetime, even after detach.
class MountTopology {
public:
    static constexpr unsigned capacity = 64;
    MountTopology() = default;
    ~MountTopology();
    MountTopology(const MountTopology&) = delete;
    MountTopology& operator=(const MountTopology&) = delete;

    long insert(MountView&);
    long remove(MountView&, MountView*& retired);
    bool contains(const MountView*) const;

    unsigned size() const {
        return count_;
    }

    uint64_t revision() const {
        return revision_;
    }

    Path root() const;
    Path cross(const Path&) const;
    Path parent(const Path&) const;
    Path visible(const Path&) const; // Covered name for a published mount root.

private:
    static constexpr unsigned buckets = 128;

    struct Slot {
        MountView* view = nullptr;
        int next = -1;
    } slots_[capacity]{};

    // Store index + 1 so constant initialization gives empty buckets.
    unsigned heads_[buckets]{};
    MountView* root_ = nullptr;
    unsigned count_ = 0;
    uint64_t revision_ = 1;
    static unsigned hash(const Path&);
    MountView* covering(const Path&) const;
};

// Topology publication in any view protects the shared directory entry from
// unlink/rename. Caller holds the ancestry lease, just as for legacy mounts.
bool mountpoint(const Dentry&);
}

#pragma once
#include <kernel/vfs_nodes.hpp>

namespace kernel::vfs {
struct TopologySnapshot;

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
    static constexpr unsigned capacity = 64;
    MountTopology() = default;
    ~MountTopology();
    MountTopology(const MountTopology&) = delete;
    MountTopology& operator=(const MountTopology&) = delete;

    MountView* borrow(unsigned slot) const; // Borrow only under the topology lease.
    bool leaf(const MountView&) const;
    bool can_advance(unsigned changes) const;
    long touch();
    long capture(TopologySnapshot&) const;
    unsigned drain(MountView** retired); // Destruction only; caller provides capacity slots.
    long insert(MountView&);
    long remove(MountView&, MountView*& retired, bool final_retirement = false);
    bool contains(const MountView*) const;

    unsigned size() const {
        return count_;
    }

    uint64_t revision() const {
        return revision_;
    }

    Path root() const;
    bool may_cover_child(const Path& parent, uint64_t inode) const;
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

// Snapshot order is parent-before-child even after index holes are reused.
// Declaration must precede lock guards: its destructor drops pins outside locks.
struct TopologySnapshot {
    TopologySnapshot() = default;
    ~TopologySnapshot();
    TopologySnapshot(const TopologySnapshot&) = delete;
    TopologySnapshot& operator=(const TopologySnapshot&) = delete;
    unsigned count = 0;
    uint64_t revision = 0;
    MountView* views[MountTopology::capacity]{};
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

#pragma once
#include <kernel/vfs.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/vfs_topology.hpp>

namespace kernel::vfs {
// Read-side topology leases coexist with disjoint directory mutations. Rename
// takes the writer lease; it cannot change ancestry during a resolver/getcwd walk.
// No upgrade/recursion. Backend lookup/entry callbacks inherit the caller's lease.
class NamespaceRead {
public:
    explicit NamespaceRead(MountNamespace* space = nullptr);
    ~NamespaceRead();
    NamespaceRead(const NamespaceRead&) = delete;

private:
    unsigned token_, scope_token_ = 0;
    MountNamespace* scope_ = nullptr;
};

class NamespaceWrite {
public:
    explicit NamespaceWrite(MountNamespace* space = nullptr);
    ~NamespaceWrite();
    NamespaceWrite(const NamespaceWrite&) = delete;

private:
    unsigned scope_token_ = 0;
    MountNamespace* scope_ = nullptr;
};

// Caller holds NamespaceRead or NamespaceWrite. Optional missing_parent/leaf
// identify only a missing final component, including an expanded symlink target.
long resolve_locked(const Path&, const char*, Path&, const security::Credentials*, bool confined,
                    bool follow_final, Path* missing_parent = nullptr, char* leaf = nullptr,
                    bool secure = false, MountNamespace* space = nullptr);

// Scoped traversal uses the supplied attachment index exclusively. Caller holds
// NamespaceRead/Write and keeps the table stable for resolve_scoped_locked.
// The unlocked wrappers acquire the current ancestry read lease themselves.
long resolve_scoped_locked(const MountTopology&, const Path&, const char*, Path&,
                           const security::Credentials* = nullptr, bool confined = false,
                           bool follow_final = true, Path* missing_parent = nullptr,
                           char* leaf = nullptr, bool secure = false);
long resolve_scoped(const MountTopology&, const Path&, const char*, Path&,
                    const security::Credentials* = nullptr, bool confined = false,
                    bool follow_final = true);
long path_scoped(const MountTopology&, const Path&, char*, size_t);
long path_scoped_locked(const MountTopology&, const Path&, char*, size_t);

// Kernel mount publication only. This is not a userspace unmount operation:
// detach preserves existing pins, and the filesystem owner still retires children
// and cache/backing. A mount has one publication lifetime and no bind aliases.
// Boot-only publication before process creation. Keeps embedded recovery and devfs.
long publish_boot_root(const Path&);
void disk_root_boot();

class MountBinding {
public:
    MountBinding() = default;
    ~MountBinding();
    MountBinding(const MountBinding&) = delete;
    long attach(const Path& covered, const Path& root);
    void detach();
    // Preparation executes under topology exclusion; failure preserves publication.
    long detach_if(long (*prepare)(void*, unsigned binding_pins), void*);

private:
    Path root_;
};

// Trusted in-memory namespace operations, not userspace mutation authority.
// Writable disk backends will need preparation/commit integration; these calls
// alone do not form an on-disk metadata transaction.
// This initial manager caches complete directories (at most 4096 children).
// The caller interns inode numbers and owns operations/data backing through the
// inode's final release. namespace_inode returns one owned Node reference.
// Membership owns children and children own ancestry: retire every child before
// dropping a filesystem root. Detaching a MountBinding does not do this for you.
Path namespace_root(uint64_t device);
Node* namespace_inode(const Path& filesystem_root, uint64_t inode, uint32_t mode, const Operations*,
                      const uint8_t* data = nullptr, size_t bytes = 0);
long namespace_link(const Path& directory, const char* name, Node&, Path* result = nullptr,
                    uint64_t expected_revision = 0);
long namespace_unlink(const Path& directory, const char* name, bool remove_directory = false);
long namespace_rename(const Path& source, const char* old_name, const Path& destination,
                      const char* new_name);
uint64_t namespace_revision(const Path& directory);
bool namespace_current(const Path& directory, uint64_t revision);

struct NamespaceStatistics {
    uint64_t mounts, inodes, dentries;
};

NamespaceStatistics namespace_statistics();
void namespace_mutation_test();
}

#pragma once
#include <kernel/vfs.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/vfs_topology.hpp>

namespace kernel::vfs {
// Admission briefly uses global ancestry exclusion. Scoped readers then keep
// ordered local topology/backing leases, without a global lock across lookup or
// filesystem I/O. Legacy/raw-table fixtures retain the global fallback.
class NamespaceLease {
public:
    NamespaceLease(bool writer, MountNamespace*, const Path&, const Path&);
    ~NamespaceLease();
    NamespaceLease(const NamespaceLease&) = delete;

private:
    static constexpr unsigned scopes_limit = 3;
    static constexpr unsigned backing_limit = scopes_limit * MountTopology::capacity + 2;
    // Only count-delimited prefixes are initialized; avoid clearing kilobytes
    // of unused capacity on every ordinary path lookup.
    MountNamespace* scopes_[scopes_limit];
    unsigned scope_tokens_[scopes_limit];
    Mount* backings_[backing_limit];
    unsigned backing_tokens_[backing_limit];
    unsigned scope_count_ = 0, backing_count_ = 0, global_token_ = 0;
    bool writer_, global_ = true;
    void add_backing(Mount*);
    void collect(MountNamespace*, const Path&, const Path&);
};

class NamespaceRead {
public:
    explicit NamespaceRead(MountNamespace* space = nullptr, const Path& first = {},
                           const Path& second = {}) : lease_(false, space, first, second) {}
    NamespaceRead(const NamespaceRead&) = delete;
private:
    NamespaceLease lease_;
};

class NamespaceWrite {
public:
    explicit NamespaceWrite(MountNamespace* space = nullptr, const Path& first = {},
                            const Path& second = {}) : lease_(true, space, first, second) {}
    NamespaceWrite(const NamespaceWrite&) = delete;
private:
    NamespaceLease lease_;
};

bool prepare_mount_ancestry(Mount&); // Allocation outside all topology leases.

// Caller holds NamespaceRead or NamespaceWrite. Optional missing_parent/leaf
// identify only a missing final component, including an expanded symlink target.
long resolve_locked(const Path&, const char*, Path&, const security::Credentials*, bool confined,
                    bool follow_final, Path* missing_parent = nullptr, char* leaf = nullptr,
                    bool secure = false, MountNamespace* space = nullptr);

// Absolute traversal uses the selected index; relative foreign-FD traversal
// follows its original published index. Caller holds NamespaceRead/Write with
// both the selected namespace and base path. Raw-table wrappers use the legacy
// global lease; process paths use the namespace owner wrappers.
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
// and cache/backing. Legacy bindings have one publication lifetime; scoped
// filesystem aliases instead use independently retained MountViews.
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

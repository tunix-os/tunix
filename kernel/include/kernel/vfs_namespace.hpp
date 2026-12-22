// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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
    friend class Walk;
    void acquire(MountNamespace*, const Path&, const Path&);
    void drop();
    static constexpr unsigned scopes_limit = 3;
    MountNamespace* scopes_[scopes_limit];
    unsigned scope_tokens_[scopes_limit];
    Mount* extra_[2]{};
    unsigned scope_count_ = 0, backing_token_ = 0, global_token_ = 0;
    bool writer_, global_ = true;
    Mount* backing_at_boundary(uintptr_t, bool reverse) const;
    void release_admission();
    void collect(MountNamespace*, const Path&, const Path&);
};

class NamespaceRead {
public:
    explicit NamespaceRead(MountNamespace* space = nullptr, const Path& first = {},
                           const Path& second = {})
        : lease_(false, space, first, second) {}

    NamespaceRead(const NamespaceRead&) = delete;

private:
    NamespaceLease lease_;
};

class NamespaceWrite {
public:
    explicit NamespaceWrite(MountNamespace* space = nullptr, const Path& first = {},
                            const Path& second = {})
        : lease_(true, space, first, second) {}

    NamespaceWrite(const NamespaceWrite&) = delete;

private:
    NamespaceLease lease_;
};

class Walk;

/// Operands are pinned by the caller. Names are private copies, never
/// borrowed from mutable dentries across the provider call.
struct Change {
    enum Kind { create, remove, link, rename } kind;

    const Path& directory;
    const char* name;
    const Path* source = nullptr;
    const Path* destination = nullptr;
    const char* new_name = nullptr;
    const Path* victim = nullptr;
    Path* result = nullptr;
    File* opening = nullptr; ///< Atomic create-and-open, if requested.
    unsigned flags = 0;
    uint32_t mode = 0;
    unsigned mask = 0;
    const char* target = nullptr;
};

/** Dynamic namespace hooks. Probe runs under the namespace lease, fetch
 * runs outside it. Admission and mutation have their own rules below.
 * A null component requests attributes on the retained inode. A miss returns
 * EAGAIN. Fetch must install a result (including ENOENT) or report an error.
 * The backend supplies one observation epoch per walk, including TTL-zero hits. */
struct Deferred {
    long (*probe)(const Path&, const char*, Path*, const security::Credentials&, uint64_t&);
    long (*fetch)(const Path&, const char*, const security::Credentials&, File*);
    /// Enumerate through the open handle with no topology lease. No submounts.
    long (*entries)(File&, int64_t, tunix_dirent*, size_t);
    /// Final attachment policy under topology exclusion. No daemon calls.
    long (*admit)(const Path& root, const Path& covered) = nullptr;
    /// Reserve under writer admission. Use Walk::outside for the actual RPC.
    /// Publish once after reacquisition. A failed mutation is never replayed.
    long (*change)(Walk&, const Change&, const security::Credentials&) = nullptr;
};

/** Retry only side-effect-free cache misses. Rewalk from the original pinned
 * base so rename, detach, symlinks and access checks use current topology.
 * No thread-local state or allocations on local filesystems. */
class Walk {
public:
    explicit Walk(const security::Credentials* authority) : authority_(authority) {}

    template <class F>
    long run(bool writer, MountNamespace* space, const Path& base, const Path& other, F body) {
        for (;;) {
            long result;
            {
                NamespaceLease topology(writer, space, base, other);
                lease_ = &topology;
                space_ = space;
                base_ = &base;
                other_ = &other;
                result = body();
                lease_ = nullptr;
            }
            if (!pending_)
                return result;
            auto path = static_cast<Path&&>(pending_);
            if (auto error = fetch(path))
                return error;
        }
    }

    /// For a reserved edit only. The change owns pinned inputs and must
    /// validate any mutable topology before using it after the call.
    template <class F> long outside(F operation) {
        lease_->drop();
        auto result = operation();
        lease_->acquire(space_, *base_, *other_);
        return result;
    }

    /// Park behind a reservation *before* sending a mutation. No state
    /// changes are allowed when requesting a fresh walk.
    long retry(const Path& path) {
        pending_ = path;
        *component_ = 0;
        return -TU_EAGAIN;
    }

    long lookup(const Path&, const char*, Path&);
    /// An optional pinned description lets a provider stat an unlinked handle.
    long refresh(const Path&, File* = nullptr);

private:
    long fetch(const Path&);
    long probe(const Path&, const char*, Path*);
    const security::Credentials* authority_;
    NamespaceLease* lease_ = nullptr;
    MountNamespace* space_ = nullptr;
    const Path *base_ = nullptr, *other_ = nullptr;
    Path pending_;
    File* handle_ = nullptr;
    uint64_t epoch_ = 0;
    char component_[TU_NAME_MAX + 1];
};

bool prepare_mount_ancestry(Mount&); // Allocation outside all topology leases.

// Caller holds NamespaceRead or NamespaceWrite. Optional missing_parent/leaf
// identify only a missing final component, including an expanded symlink target.
long resolve_locked(const Path&, const char*, Path&, const security::Credentials*, bool confined,
                    bool follow_final, Path* missing_parent = nullptr, char* leaf = nullptr,
                    bool secure = false, MountNamespace* space = nullptr, Walk* walk = nullptr);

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

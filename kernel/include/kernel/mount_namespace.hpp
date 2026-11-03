#pragma once
#include <kernel/vfs_namespace.hpp>

namespace kernel::vfs {
struct MountNamespace;
constexpr unsigned max_mount_namespaces = 32;
constexpr unsigned max_retained_mount_views = 2048;

// Trusted kernel API only. No userspace mount/join authority, propagation policy,
// process switching or implicit import of legacy mounts is granted here.
// Final release is sleepable thread context, without external topology locks.
// Every call requires an existing owning namespace reference. Namespace IDs are
// observations, never join capabilities; identities are never recycled.
long create_mount_namespace(const Path& backing_root, MountNamespace*& result);
void retain(MountNamespace&);
void release(MountNamespace*);
uint64_t namespace_identity(const MountNamespace&);
Path namespace_root(MountNamespace&);
long namespace_attach(MountNamespace&, const Path& covered, const Path& backing_root, Path& result);
long namespace_detach(MountNamespace&, const Path& attachment);
long namespace_resolve(MountNamespace&, const Path& base, const char*, Path& result,
                       const security::Credentials* = nullptr, bool confined = false,
                       bool follow_final = true);
long namespace_path(MountNamespace&, const Path&, char*, size_t);

// Outputs must start empty. Failure leaves them empty and source state intact.
// Capture is coherent; a source edit during preparation yields EAGAIN. Detached
// or foreign root/cwd paths yield EXDEV; paths are never reconstructed by name.
long clone_mount_namespace(MountNamespace&, const Path& root, const Path& cwd,
                           MountNamespace*& result, Path& new_root, Path& new_cwd);

struct MountNamespaceUsage {
    unsigned namespaces, views;
};

MountNamespaceUsage mount_namespace_usage(); // Quiescent accounting; concurrent fields may differ.
void mount_namespace_test();
}

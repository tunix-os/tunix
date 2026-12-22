// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs_nodes.hpp>
#include <tunix/inotify.h>

namespace kernel::vfs::fsnotify {
/** VFS observation hooks, called in thread context after backend publication.
 * No allocation or observation failure may roll back the originating operation.
 * Names in events are borrowed until return. The mask vocabulary follows
 * Linux include/linux/fsnotify.h so the inotify adapter can use it directly.
 * @see @ref filesystem_notifications "File and directory notifications" */
inline bool interested(const Node& node, uint32_t mask) {
    return (__atomic_load_n(&node.notify_mask, __ATOMIC_ACQUIRE) & mask) != 0;
}

/// A change to the object itself, independent of the alias used to reach it.
void inode_event(Node&, uint32_t mask);
/// A successful namespace change, under ancestry exclusion. Name is one component.
void child_event(Node& parent, const char* name, uint32_t mask, uint32_t cookie = 0);
/// Pair both parent events for a committed rename, then notify any displaced
/// inode and the moved object itself. The caller pins the old and new parents.
void moved(Node& from, const char* old_name, Node& to, Dentry& source, Dentry* victim);
/// Detach a weak list in constant time under the topology writer. The output
/// slot must be empty and remain stationary until finish_unmount completes.
void begin_unmount(Mount&, Mark*& retired);
/// Drain detached marks in thread context with topology locks released. The
/// publication pin keeps the backing alive, even across a concurrent remount.
void finish_unmount(Mount&, Mark*& retired);
/// Called before inode destruction, after the last path, image or open file retires.
void evict(Node&);
/// Publish a changed name/parent atomically to descriptor observers. The caller owns
/// the ancestry writer, both parents and the backend's name index.
void move_name(Dentry&, Dentry& destination, const char* name);
/// Report a successful operation on a specific alias. No topology lease required.
void location_event(Dentry&, uint32_t mask);

inline void inode(Node& node, uint32_t mask) {
    if (interested(node, mask))
        inode_event(node, mask);
}

inline void child(Node& parent, const char* name, uint32_t mask, uint32_t cookie = 0) {
    if (interested(parent, mask & TU_IN_ALL_EVENTS))
        child_event(parent, name, mask, cookie);
}

inline void location(const Path& path, uint32_t mask) {
    if (!path)
        return;
    auto& node = *path->node;
    if (interested(node, mask) ||
        (__atomic_load_n(&node.mount->child_interest, __ATOMIC_ACQUIRE) & mask))
        location_event(*path, mask);
}
}

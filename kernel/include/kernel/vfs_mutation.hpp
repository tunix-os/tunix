// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs_namespace.hpp>

namespace kernel::vfs {
long create_node_locked(const Path& parent, const char* name, uint32_t mode, unsigned mask,
                        const char* target, const security::Credentials&, Path&, Walk&,
                        File* opening = nullptr, unsigned flags = 0);
long create_at(const Path&, const char*, uint32_t mode, unsigned mask, const char* target,
               const security::Credentials&, bool confined, MountNamespace* space = nullptr,
               Path* created = nullptr);
long remove_at(const Path&, const char*, bool directory, const security::Credentials&,
               bool confined, MountNamespace* space = nullptr);
long link_at(const Path&, const char*, const Path&, const char*, bool follow,
             const security::Credentials&, bool confined, MountNamespace* space = nullptr);
long rename_at(const Path&, const char*, const Path&, const char*, const security::Credentials&,
               bool confined, MountNamespace* space = nullptr);
long attributes_at(const Path&, const char*, const Attributes&, const security::Credentials&,
                   bool confined, bool follow, MountNamespace* space = nullptr);
/// Change the actual inode. A controlling-terminal alias can name another
/// inode, so use the path for parent notification only when it matches.
long attributes_node(Node&, const Attributes&, const security::Credentials&, const Path& alias,
                     MountNamespace*);
/// Set a regular file's length in bytes in thread context. Caller has
/// ambient lookup authority. Preserve writer exclusion and file-size limits.
long truncate_path(const Path&, const char*, uint64_t, const security::Credentials&,
                   MountNamespace*, FileSizeLimit&);
long truncate(File&, uint64_t, FileSizeLimit&);
long allocate(File&, int64_t offset, int64_t length, FileSizeLimit&, unsigned mode = 0);
long sync(File&, SyncIntent = SyncIntent::full);
/// Stream FIEMAP records in thread context, with the descriptor pinned.
/// Rights are the captured authority of that descriptor. No caller locks.
long file_extents(File&, Transfer&, uint64_t rights);
long positioned(File&, Transfer&, size_t, uint64_t, bool write);
long append_positioned(File&, Transfer&, size_t);
}

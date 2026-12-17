#pragma once
#include <kernel/vfs_namespace.hpp>

namespace kernel::vfs {
long create_node_locked(const Path& parent, const char* name, uint32_t mode, unsigned mask,
                        const char* target, const security::Credentials&, Path&);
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
long attributes_node(Node&, const Attributes&, const security::Credentials&);
long truncate(File&, uint64_t, FileSizeLimit&);
long allocate(File&, int64_t offset, int64_t length, FileSizeLimit&, unsigned mode = 0);
long sync(File&, SyncIntent = SyncIntent::full);
/// Stream FIEMAP records in thread context, with the descriptor pinned.
/// Rights are the captured authority of that descriptor. No caller locks.
long file_extents(File&, Transfer&, uint64_t rights);
long positioned(File&, Transfer&, size_t, uint64_t, bool write);
long append_positioned(File&, Transfer&, size_t);
}

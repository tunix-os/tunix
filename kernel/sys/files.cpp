// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "dispatch.hpp"
#include "../proc/user_internal.hpp"
#include "../proc/worker.hpp"
#include "../proc/exec_arguments.hpp"
#include <kernel/vfs.hpp>
#include <kernel/fsnotify.hpp>
#include <kernel/inotify.hpp>
#include <kernel/eventfd.hpp>
#include <kernel/memory.hpp>
#include <kernel/user_iovecs.hpp>
#include <kernel/user_buffer.hpp>
#include <kernel/heap.hpp>
#include <kernel/xattr.hpp>
#include <tunix/file_attributes.h>
#include <tunix/memfd.h>
#include <tunix/file_range.h>
#include <tunix/fiemap.h>
#include <kernel/record_locks.hpp>
#include <kernel/whole_file_lock.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/vfs_mutation.hpp>
#include <kernel/ipc.hpp>
#include <kernel/clock.hpp>
#include <kernel/pty.hpp>
#include <kernel/render_allocation.hpp>
#include <tunix/render_allocation.h>
#include <tunix/pty.h>

namespace kernel::user {
namespace {
// A single backend operation sees the logical concatenation. In particular,
// vectors must not split an atomic pipe write or a sequenced-packet message.
struct VectorBuffer {
    Space& space;
    IoVectors vectors{};
    unsigned count = 0;

    bool copy(size_t offset, void* data, size_t bytes, bool output) {
        auto* cursor = static_cast<uint8_t*>(data);
        for (unsigned i = 0; i < count && bytes; ++i) {
            const auto& vector = vectors[i];
            if (offset >= vector.length) {
                offset -= vector.length;
                continue;
            }
            const auto part = vector.length - offset < bytes ? vector.length - offset : bytes;
            if (offset > UINTPTR_MAX - vector.base ||
                !(output ? copy_to(space, vector.base + offset, cursor, part)
                         : copy_from(space, cursor, vector.base + offset, part)))
                return false;
            cursor += part;
            bytes -= part;
            offset = 0;
        }
        return !bytes;
    }

    static bool out(void* p, size_t offset, const void* data, size_t bytes) {
        return static_cast<VectorBuffer*>(p)->copy(offset, const_cast<void*>(data), bytes, true);
    }

    static bool in(void* p, size_t offset, void* data, size_t bytes) {
        return static_cast<VectorBuffer*>(p)->copy(offset, data, bytes, false);
    }
};

struct Pin {
    vfs::File* file;

    ~Pin() {
        vfs::put(file);
    }
};

// Descriptor operations need no pathname walk. They still observe expired
// metadata on a remote inode, including one unlinked since open.
long refresh_description(Process& process, vfs::File& file) {
    const auto& entry = file.entry;
    if (!entry || !file.node->mount->filesystem->deferred)
        return 0;
    auto authority = credentials(process);
    vfs::Walk walk(&authority);
    return walk.run(false, process.filesystem->mounts, entry, {},
                    [&] { return walk.refresh(entry, &file); });
}

long descriptor_status(Process& process, int fd, uintptr_t address, bool extended) {
    Pin pin{};
    if (auto error = vfs::get(*process.files, fd, TU_RIGHT_STAT, pin.file))
        return error;
    if (auto error = refresh_description(process, *pin.file))
        return error;
    tunix_stat status;
    vfs::stat(*pin.file, status);
    if (process.space->abi == ExecutionAbi::linux_x86_64)
        return copy_linux_stat(*process.space, address, status, extended);
    return copy_to(*process.space, address, &status, sizeof(status)) ? 0 : -TU_EFAULT;
}

long pathname(Space& space, uintptr_t address, char* output, size_t capacity) {
    // VM permissions are page granular. Snapshot up to one cache line at
    // a time through the checked copy path, never requiring a byte on a
    // subsequent page until this page is known to contain no terminator.
    for (size_t i = 0; i < capacity;) {
        if (i > UINTPTR_MAX - address)
            return -TU_EFAULT;
        const auto at = address + i;
        const auto left = memory::page_size - at % memory::page_size;
        auto bytes = capacity - i < left ? capacity - i : left;
        if (bytes > 64)
            bytes = 64;
        if (!copy_from(space, output + i, at, bytes))
            return -TU_EFAULT;
        const auto end = i + bytes;
        while (i < end)
            if (!output[i++])
                return 0;
    }
    return -TU_ENAMETOOLONG;
}

// Preserve the strict delegated-directory policy for literal paths. The VFS
// applies the same absolute/parent-component rejection to every symlink target.
bool confined_path(const char* name) {
    if (*name == '/')
        return false;
    while (*name) {
        while (*name == '/')
            ++name;
        const auto* begin = name;
        while (*name && *name != '/')
            ++name;
        if (name - begin == 2 && begin[0] == '.' && begin[1] == '.')
            return false;
    }
    return true;
}

long base_directory(Process& process, int fd, const char* name, vfs::Path& base,
                    uint64_t rights = TU_RIGHT_LOOKUP, uint64_t* inherited = nullptr) {
    if (*name == '/' || fd == TU_AT_FDCWD) {
        base = current_directory(process);
        return 0;
    }
    Pin pin{};
    vfs::Descriptor description;
    if (auto error = vfs::pin_description(*process.files, fd, rights, description))
        return error;
    pin.file = description.file;
    if (inherited && confinement::active(process))
        *inherited = description.rights;
    if (!pin.file->node || !vfs::directory(*pin.file->node))
        return -TU_ENOTDIR;
    base = pin.file->entry; // Own the path before the descriptor pin is released.
    return 0;
}
}

long file_syscall(int operation, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                  uint64_t f) {
    auto* task = current_task();
    auto& process = *task->process;
    const auto finish = [&](long result, const vfs::FileSizeLimit& limit) {
        if (limit.exceeded)
            post_signal(process, TU_SIGXFSZ, {TU_SIGXFSZ, TU_SI_KERNEL, 0, 0, 0}, task);
        return result;
    };
    auto& files = *process.files;
    if (operation == TU_READV || operation == TU_WRITEV || operation == TU_PREADV ||
        operation == TU_PWRITEV) {
        if (c > TU_IOV_MAX)
            return -TU_EINVAL;
        VectorBuffer buffer{*process.space};
        buffer.count = unsigned(c);
        if (auto error = buffer.vectors.snapshot(*process.space, b, c))
            return error;
        size_t total = 0;
        for (unsigned i = 0; i < buffer.count; ++i) {
            const auto& v = buffer.vectors[i];
            if (v.length > INT64_MAX - total)
                return -TU_EINVAL;
            if (v.length && !valid_range(v.base, v.length))
                return -TU_EFAULT;
            total += v.length;
        }
        const bool writing = operation == TU_WRITEV || operation == TU_PWRITEV;
        const bool positioned = operation == TU_PREADV || operation == TU_PWRITEV;
        Pin pin{};
        const auto rights = (writing ? TU_RIGHT_WRITE : TU_RIGHT_READ) |
                            (positioned ? uint64_t(TU_RIGHT_SEEK) : uint64_t(0));
        if (auto error = vfs::get(files, int(a), rights, pin.file))
            return error;
        vfs::Transfer transfer{&buffer, VectorBuffer::out, VectorBuffer::in};
        if (!writing)
            return positioned ? vfs::positioned(*pin.file, transfer, total, d, false)
                              : vfs::read(*pin.file, transfer, total);
        transfer.file_size.ceiling = file_size_limit(process);
        const auto result = positioned ? vfs::positioned(*pin.file, transfer, total, d, true)
                                       : vfs::write(*pin.file, transfer, total);
        return finish(result, transfer.file_size);
    }

    if (operation == TU_FSTAT)
        return descriptor_status(process, int(a), b, false);
    auto* mounts = process.filesystem->mounts;
    const bool capability =
        capability_mode(process) || !confinement::allows(process, TU_ALLOW_PATHS);
    const bool ambient_writes = confinement::allows(process, TU_ALLOW_MUTATE_PATHS);
    constexpr uint64_t changes = confinement::path_mutations;
    const auto mask = creation_mask(process);
    bool secure;
    {
        LockedIrq guard(process.authority_lock);
        secure = process.secure_exec;
    }
    // Both operands of link/rename share one traversal policy. Any mutation
    // without ambient write authority must start *and stay* beneath an
    // explicitly delegated directory, including every symlink expansion.
    bool scoped = capability;
    auto at_base = [&](int fd, uintptr_t pointer, char* name, vfs::Path& base,
                       uint64_t rights) -> long {
        if (auto error = pathname(*process.space, pointer, name, TU_PATH_MAX))
            return error;
        scoped |= !ambient_writes && (rights & changes);
        if (scoped && (fd == TU_AT_FDCWD || !confined_path(name)))
            return -TU_EPERM;
        return base_directory(process, fd, name, base, TU_RIGHT_LOOKUP | rights);
    };
    if (operation == TU_TRUNCATE) {
        if (int64_t(b) < 0)
            return -TU_EINVAL;
        char name[TU_PATH_MAX];
        vfs::Path base;
        if (auto error = at_base(TU_AT_FDCWD, a, name, base, TU_RIGHT_WRITE))
            return error;
        vfs::FileSizeLimit limit{file_size_limit(process)};
        return finish(vfs::truncate_path(base, name, b, credentials(process), mounts, limit),
                      limit);
    }
    if (operation == TU_EVENTFD || operation == TU_EVENTFD2) {
        if (a > UINT32_MAX || (operation == TU_EVENTFD2 && b > UINT32_MAX))
            return -TU_EINVAL;
        return vfs::eventfd(files, unsigned(a), operation == TU_EVENTFD ? 0 : unsigned(b));
    }
    if (operation == TU_INOTIFY_INIT || operation == TU_INOTIFY_INIT1) {
        if (operation == TU_INOTIFY_INIT1 && a > UINT32_MAX)
            return -TU_EINVAL;
        return vfs::inotify::create(files, operation == TU_INOTIFY_INIT ? 0 : unsigned(a),
                                    credentials(process).user.effective);
    }
    if (operation == TU_INOTIFY_ADD_WATCH || operation == TU_INOTIFY_ADD_WATCH_AT ||
        operation == TU_INOTIFY_RM_WATCH) {
        Pin pin{};
        if (auto error = vfs::get(files, int(a), TU_RIGHT_IOCTL, pin.file))
            return error;
        if (operation == TU_INOTIFY_RM_WATCH)
            return vfs::inotify::remove(*pin.file, int(b));
        const bool at = operation == TU_INOTIFY_ADD_WATCH_AT;
        const auto events = at ? d : c;
        if (events > UINT32_MAX)
            return -TU_EINVAL;
        if (auto error = vfs::inotify::validate(*pin.file, uint32_t(events)))
            return error;
        char name[TU_PATH_MAX];
        vfs::Path base, target;
        if (auto error =
                at_base(at ? int(b) : TU_AT_FDCWD, at ? c : b, name, base, TU_RIGHT_READDIR))
            return error;
        // Admission and registration form one read-side transaction. An
        // unlink, replacement or final detach cannot slip between them.
        const auto authority = credentials(process);
        vfs::Walk walk(&authority);
        return walk.run(false, mounts, base, {}, [&]() -> long {
            if (auto error = vfs::resolve_locked(base, name, target, &authority, scoped,
                                                 !(events & TU_IN_DONT_FOLLOW), nullptr, nullptr,
                                                 false, mounts, &walk))
                return error;
            return vfs::inotify::watch(*pin.file, target, uint32_t(events), authority);
        });
    }
    if (operation == TU_IOCTL &&
        (b == TU_FS_IOC_GETFLAGS || b == TU_FS_IOC_SETFLAGS || b == TU_FS_IOC_GETVERSION)) {
        const bool setting = b == TU_FS_IOC_SETFLAGS;
        Pin pin{};
        const auto rights = TU_RIGHT_IOCTL | (setting ? TU_RIGHT_METADATA : TU_RIGHT_STAT);
        if (auto error = vfs::get(files, int(a), rights, pin.file))
            return error;
        const auto& path = pin.file->entry;
        if (!path || !path->node || !path->node->mount->filesystem->file_attributes)
            return -TU_ENOTTY;
        uint32_t word = 0;
        if (setting) {
            if (vfs::mount_restrictions(path) & vfs::mount_readonly)
                return -TU_EROFS;
            if (!copy_from(*process.space, &word, c, sizeof(word)))
                return -TU_EFAULT;
        }
        auto& node = *path->node;
        if (auto error =
                node.mount->filesystem->file_attributes(node, credentials(process), b, word))
            return error;
        if (setting)
            vfs::fsnotify::location(path, TU_IN_ATTRIB);
        if (!setting && !copy_to(*process.space, c, &word, sizeof(word)))
            return -TU_EFAULT;
        return 0;
    }
    if (operation == TU_XATTR) {
        using Request = vfs::UserAttribute;
        constexpr auto conditions = TU_XATTR_CREATE | TU_XATTR_REPLACE;
        const auto op = f & TU_XATTR_OP_MASK;
        const bool descriptor = f & TU_XATTR_DESCRIPTOR;
        if (f & ~uint64_t(conditions | TU_XATTR_OP_MASK | TU_XATTR_NOFOLLOW |
                          TU_XATTR_DESCRIPTOR) ||
            (descriptor && (b || (f & TU_XATTR_NOFOLLOW))) || (f & conditions) == conditions ||
            (op != TU_XATTR_SET && (f & conditions)) || (op == TU_XATTR_REMOVE && (d || e)) ||
            (op == TU_XATTR_LIST && c))
            return -TU_EINVAL;
        if (op == TU_XATTR_SET && e > TU_XATTR_SIZE_MAX)
            return -TU_E2BIG;

        char attr[TU_XATTR_NAME_MAX + 1];
        const size_t limit = op == TU_XATTR_LIST ? TU_XATTR_LIST_MAX : TU_XATTR_SIZE_MAX;
        Request request{unsigned(f), nullptr, 0, nullptr, e < limit ? e : limit};
        if (op != TU_XATTR_LIST) {
            if (auto error = pathname(*process.space, c, attr, sizeof(attr)))
                return error == -TU_ENAMETOOLONG ? -TU_ERANGE : error;
            for (unsigned i = 0; i < Request::prefix_bytes; ++i)
                if (attr[i] != Request::prefix[i])
                    return -TU_ENOTSUP;
            request.name = reinterpret_cast<uint8_t*>(attr + Request::prefix_bytes);
            while (request.name[request.length])
                ++request.length;
            if (!request.length)
                return -TU_EINVAL;
        }
        const auto rights = request.changes() ? TU_RIGHT_METADATA : TU_RIGHT_STAT;
        auto authority = credentials(process);
        vfs::Path node;
        if (descriptor) {
            Pin pin{};
            if (auto error = vfs::get(files, int(a), rights, pin.file))
                return error;
            if (!pin.file->entry)
                return -TU_ENOTSUP;
            node = pin.file->entry;
        } else {
            char name[TU_PATH_MAX];
            vfs::Path base;
            if (auto error = at_base(int(a), b, name, base, rights))
                return error;
            if (auto error = vfs::resolve(base, name, node, &authority, scoped,
                                          !(f & TU_XATTR_NOFOLLOW), mounts))
                return error;
        }
        auto& inode = *node->node;
        const auto callback = inode.mount->filesystem->xattr;
        if (!callback)
            return -TU_ENOTSUP;
        if (request.changes() && (vfs::mount_restrictions(node) & vfs::mount_readonly))
            return -TU_EROFS;

        // Both user copies can fault through the same filesystem. The path
        // stays pinned, but no descriptor, namespace or backend lock survives.
        struct Storage {
            void* data;

            ~Storage() {
                memory::deallocate(data);
            }
        } storage{request.size ? memory::allocate(request.size) : nullptr};

        request.buffer = static_cast<uint8_t*>(storage.data);
        if (request.size && !request.buffer)
            return -TU_ENOMEM;
        if (op == TU_XATTR_SET && e && !copy_from(*process.space, request.buffer, d, e))
            return -TU_EFAULT;
        const auto result = callback(inode, authority, request);
        if (result >= 0 && request.changes())
            vfs::fsnotify::location(node, TU_IN_ATTRIB);
        if (result <= 0 || !request.size || request.changes())
            return result;
        if (size_t(result) > request.size)
            return -TU_ERANGE;
        return copy_to(*process.space, d, request.buffer, result) ? result : -TU_EFAULT;
    }
    if (operation == TU_ACL_GET || operation == TU_ACL_SET) {
        const bool vector = f == TU_ACL_VECTOR;
        constexpr auto entry_bytes = sizeof(tunix_acl_entry);
        if (c > TU_ACL_DEFAULT || (f && !vector) ||
            (vector ? e % entry_bytes || e / entry_bytes > TU_ACL_VECTOR_MAX
                    : e != sizeof(tunix_acl)))
            return -TU_EINVAL;
        const bool setting = operation == TU_ACL_SET;
        tunix_acl wire{};
        security::PosixAcl acl;
        if (setting) {
            if (!vector) {
                if (!copy_from(*process.space, &wire, d, sizeof(wire)))
                    return -TU_EFAULT;
                if (wire.count > TU_ACL_MAX || wire.reserved)
                    return -TU_EINVAL;
            }
            auto* entries = acl.prepare(vector ? unsigned(e / entry_bytes) : wire.count);
            if (!entries)
                return -TU_ENOMEM;
            if (vector) {
                if (e && !copy_from(*process.space, entries, d, e))
                    return -TU_EFAULT;
            } else {
                for (unsigned i = 0; i < acl.count; ++i)
                    entries[i] = wire.entries[i];
            }
            if (!acl.valid())
                return -TU_EINVAL;
        }
        auto authority = credentials(process);
        vfs::Path node, base;
        Pin pin{};
        char name[TU_PATH_MAX];
        const auto rights = setting ? TU_RIGHT_METADATA : TU_RIGHT_STAT;
        if (b) {
            if (auto error = at_base(int(a), b, name, base, rights))
                return error;
        } else {
            if (auto error = vfs::get(files, int(a), rights, pin.file))
                return error;
            if (!pin.file->node)
                return -TU_EINVAL;
            node = pin.file->entry;
        }
        {
            // Serialize ACL replacement with pathname authorization and writable opens.
            vfs::NamespaceWrite topology(mounts, base, node);
            if (b)
                if (auto error = vfs::resolve_locked(base, name, node, &authority, scoped, true,
                                                     nullptr, nullptr, false, mounts))
                    return error;
            auto& inode = *node->node;
            if (!inode.mount->filesystem->acl)
                return -TU_ENOTSUP;
            tunix_stat status;
            vfs::stat(inode, status);
            if (setting) {
                if (vfs::mount_restrictions(node) & vfs::mount_readonly)
                    return -TU_EROFS;
                if (authority.user.effective && authority.user.effective != status.st_uid)
                    return -TU_EPERM;
            }
            if (auto error = inode.mount->filesystem->acl(inode, c == TU_ACL_DEFAULT, acl, setting,
                                                          authority.user.effective &&
                                                              !authority.member(status.st_gid)))
                return error;
            if (setting) {
                vfs::fsnotify::location(node, TU_IN_ATTRIB);
                return 0;
            }
        }
        if (vector) {
            if (!d && !e)
                return acl.count;
            const auto needed = acl.count * entry_bytes;
            if (e < needed)
                return -TU_ERANGE;
            if (needed && !copy_to(*process.space, d, acl.entries(), needed))
                return -TU_EFAULT;
            return acl.count;
        }
        if (acl.count > TU_ACL_MAX)
            return -TU_ERANGE;
        wire.count = acl.count;
        for (unsigned i = 0; i < acl.count; ++i)
            wire.entries[i] = acl.entries()[i];
        return copy_to(*process.space, d, &wire, sizeof(wire)) ? 0 : -TU_EFAULT;
    }
    if (operation == TU_MKFIFOAT || operation == TU_MKDIRAT || operation == TU_UNLINKAT ||
        operation == TU_SYMLINKAT || operation == TU_READLINKAT || operation == TU_RENAMEAT ||
        operation == TU_LINKAT || operation == TU_FCHMODAT || operation == TU_FCHOWNAT ||
        operation == TU_UTIMENSAT) {
        char name[TU_PATH_MAX], second[TU_PATH_MAX];
        vfs::Path base, other;
        auto authority = credentials(process);
        if (operation == TU_SYMLINKAT) {
            if (auto error = pathname(*process.space, a, second, sizeof(second)))
                return error;
            if (!*second)
                return -TU_ENOENT;
            if (auto error = at_base(int(b), c, name, base, TU_RIGHT_CREATE))
                return error;
            return vfs::create_at(base, name, TU_S_IFLNK | 0777, 0, second, authority, scoped,
                                  mounts);
        }
        const auto rights = (operation == TU_MKDIRAT || operation == TU_MKFIFOAT)
                                ? uint64_t(TU_RIGHT_CREATE)
                            : operation == TU_UNLINKAT   ? uint64_t(TU_RIGHT_UNLINK)
                            : operation == TU_RENAMEAT   ? TU_RIGHT_RENAME | TU_RIGHT_UNLINK
                            : operation == TU_LINKAT     ? uint64_t(TU_RIGHT_LINK)
                            : operation == TU_READLINKAT ? uint64_t(0)
                                                         : uint64_t(TU_RIGHT_METADATA);
        Pin timestamp_file{};
        if (operation == TU_UTIMENSAT && !b) {
            if (d)
                return -TU_EINVAL;
            if (auto error = vfs::get(files, int(a), TU_RIGHT_METADATA, timestamp_file.file))
                return error;
            if (!timestamp_file.file->node)
                return -TU_EINVAL;
        } else if (auto error = at_base(int(a), b, name, base, rights))
            return error;
        if (operation == TU_MKDIRAT || operation == TU_MKFIFOAT)
            return vfs::create_at(base, name,
                                  (operation == TU_MKDIRAT ? TU_S_IFDIR : TU_S_IFIFO) |
                                      (unsigned(c) & 07777),
                                  mask, nullptr, authority, scoped, mounts);
        if (operation == TU_UNLINKAT) {
            if (c & ~uint64_t(TU_AT_REMOVEDIR))
                return -TU_EINVAL;
            return vfs::remove_at(base, name, bool(c & TU_AT_REMOVEDIR), authority, scoped, mounts);
        }
        if (operation == TU_LINKAT || operation == TU_RENAMEAT) {
            if (operation == TU_LINKAT && (e & ~uint64_t(TU_AT_SYMLINK_FOLLOW)))
                return -TU_EINVAL;
            if (auto error = at_base(int(c), d, second, other,
                                     TU_RIGHT_CREATE | (operation == TU_RENAMEAT
                                                            ? TU_RIGHT_RENAME | TU_RIGHT_UNLINK
                                                            : uint64_t(0))))
                return error;
            return operation == TU_LINKAT
                       ? vfs::link_at(base, name, other, second, e & TU_AT_SYMLINK_FOLLOW,
                                      authority, scoped, mounts)
                       : vfs::rename_at(base, name, other, second, authority, scoped, mounts);
        }
        if (operation == TU_READLINKAT) {
            if (!d || d > INT64_MAX)
                return -TU_EINVAL;
            vfs::Path node;
            if (auto error = vfs::resolve(base, name, node, &authority, scoped, false, mounts))
                return error;
            auto callback = node->node->mount->filesystem->readlink;
            if ((node->node->mode & TU_S_IFMT) != TU_S_IFLNK || !callback)
                return -TU_EINVAL;
            const auto count = callback(*node->node, second, sizeof(second));
            if (count < 0)
                return count;
            const auto amount = uint64_t(count) < d ? uint64_t(count) : d;
            return copy_to(*process.space, c, second, amount) ? long(amount) : -TU_EFAULT;
        }
        vfs::Attributes value;
        const auto flags = operation == TU_FCHOWNAT ? e : d;
        if (flags & ~uint64_t(TU_AT_SYMLINK_NOFOLLOW))
            return -TU_EINVAL;
        if (operation == TU_FCHMODAT) {
            value.fields = vfs::Attributes::mode_bit;
            value.mode = unsigned(c);
        } else if (operation == TU_FCHOWNAT) {
            value.fields = vfs::Attributes::owner_bit;
            value.uid = uint32_t(c);
            value.gid = uint32_t(d);
        } else {
            tunix_timespec times[2]{{0, TU_UTIME_NOW}, {0, TU_UTIME_NOW}};
            if (c && !copy_from(*process.space, times, c, sizeof(times)))
                return -TU_EFAULT;
            uint64_t now;
            if (!clock::realtime(now))
                return -TU_EIO;
            value.fields = vfs::Attributes::times_bit;
            for (unsigned i = 0; i < 2; ++i) {
                auto t = times[i];
                if (t.tv_nsec == TU_UTIME_OMIT) {
                    value.fields |= i ? vfs::Attributes::mtime_omit : vfs::Attributes::atime_omit;
                    continue;
                }
                if (t.tv_nsec == TU_UTIME_NOW)
                    t = {int64_t(now / 1000000000), int64_t(now % 1000000000)};
                if (t.tv_nsec < 0 || t.tv_nsec >= 1000000000)
                    return -TU_EINVAL;
                (i ? value.mtime : value.atime) = t;
            }
            if (times[0].tv_nsec == TU_UTIME_NOW && times[1].tv_nsec == TU_UTIME_NOW)
                value.fields |= vfs::Attributes::times_now;
        }
        if (timestamp_file.file) {
            return vfs::attributes_node(*timestamp_file.file->node, value, authority,
                                        timestamp_file.file->entry, mounts);
        }
        return vfs::attributes_at(base, name, value, authority, scoped,
                                  !(flags & TU_AT_SYMLINK_NOFOLLOW), mounts);
    }
    const bool access_check = operation == TU_ACCESS || operation == TU_FACCESSAT;
    const bool path_operation = access_check || operation == TU_OPEN || operation == TU_OPENAT ||
                                operation == TU_STAT || operation == TU_STATFS ||
                                operation == TU_FSTATAT || operation == TU_GETCWD ||
                                operation == TU_CHDIR || operation == TU_FCHDIR;
    const bool confined = path_operation && capability;
    if (confined && (operation == TU_GETCWD || operation == TU_CHDIR || operation == TU_FCHDIR))
        return -TU_EPERM;
    if (access_check || operation == TU_OPEN || operation == TU_OPENAT || operation == TU_STAT ||
        operation == TU_FSTATAT || operation == TU_STATFS || operation == TU_CHDIR) {
        const bool at =
            operation == TU_OPENAT || operation == TU_FSTATAT || operation == TU_FACCESSAT;
        if (access_check && (((at ? c : b) & ~uint64_t(7)) ||
                             (at && (d & ~uint64_t(TU_AT_EACCESS | TU_AT_SYMLINK_NOFOLLOW))))) {
            return -TU_EINVAL;
        }
        const int dirfd = at ? int(a) : TU_AT_FDCWD;
        const auto open_flags = unsigned(at ? c : b);
        const bool linux_worker = process.space->abi == ExecutionAbi::linux_x86_64;
        const bool empty_path = linux_worker && operation == TU_FSTATAT && (d & 0x1000);
        char name[TU_PATH_MAX];
        if (empty_path && !b)
            name[0] = 0;
        else if (auto error = pathname(*process.space, at ? b : a, name, sizeof(name)))
            return error;
        if (empty_path) {
            d &= ~uint64_t(0x1000);
            if (!*name) {
                if (dirfd != TU_AT_FDCWD)
                    return descriptor_status(process, dirfd, c, e != 0);
                name[0] = '.';
                name[1] = 0;
            }
        }
        if (process.domain && (operation == TU_OPEN || operation == TU_OPENAT) && *name == '/' &&
            (open_flags == (TU_O_RDONLY | TU_O_CLOEXEC | TU_O_IMAGE_SOURCE) ||
             (linux_worker && open_flags == TU_O_CLOEXEC))) {
            // An exact image source is a delegated object, independent of
            // path authority. No directory, symlink or mount traversal.
            const auto fd = confinement::library(process, name);
            if (fd != -TU_ENOENT || confined ||
                (!linux_worker && !confinement::allows(process, TU_ALLOW_EXEC)))
                return fd;
        }
        const bool relative = dirfd != TU_AT_FDCWD && name[0] != '/';
        const bool opening = operation == TU_OPEN || operation == TU_OPENAT;
        const bool delegated = confined || (opening && !ambient_writes && relative);
        if (delegated && (!relative || !confined_path(name)))
            return -TU_EPERM;
        const bool sink_only =
            linux_worker && !ambient_writes && !relative && opening && (open_flags & TU_O_ACCMODE);
        if (!ambient_writes && !relative && !sink_only &&
            ((opening && (open_flags & (TU_O_ACCMODE | TU_O_CREAT | TU_O_TRUNC))) ||
             (access_check && (open_flags & 2))))
            return -TU_EPERM;
        auto authority = credentials(process);
        if (access_check && !(at && (d & TU_AT_EACCESS))) {
            authority.user.effective = authority.user.real;
            authority.group.effective = authority.group.real;
        }
        vfs::Path base;
        uint64_t inherited = TU_RIGHT_ALL;
        const auto base_error =
            base_directory(process, dirfd, name, base,
                           TU_RIGHT_LOOKUP | ((operation == TU_OPEN || operation == TU_OPENAT) &&
                                                      (open_flags & TU_O_CREAT)
                                                  ? uint64_t(TU_RIGHT_CREATE)
                                                  : uint64_t(0)),
                           &inherited);
        if (base_error)
            return base_error;
        if (opening) {
            // A directory opened through ambient lookup must not become an
            // independent grant to mutate through openat, fchmod or an alias.
            if (!ambient_writes && !relative)
                inherited &= ~changes;
            return vfs::open(files, base, name, open_flags, &authority, delegated,
                             unsigned(at ? d : c), mask, secure, mounts,
                             inherited | (sink_only ? uint64_t(TU_RIGHT_WRITE) : 0), sink_only);
        }
        if (operation == TU_FSTATAT && (d & ~uint64_t(TU_AT_SYMLINK_NOFOLLOW)))
            return -TU_EINVAL;
        vfs::Path node;
        const auto lookup_error =
            vfs::resolve(base, name, node, &authority, confined,
                         !((operation == TU_FSTATAT || operation == TU_FACCESSAT) &&
                           (d & TU_AT_SYMLINK_NOFOLLOW)),
                         mounts);
        if (lookup_error)
            return lookup_error;
        if (operation == TU_CHDIR) {
            if (!vfs::directory(*node))
                return -TU_ENOTDIR;
            // Share the backend's mode/ACL decision with pathname search.
            if (!vfs::permitted(*node->node, authority, 1))
                return -TU_EACCES;
            set_directory(process, node);
            return 0;
        }
        if (operation == TU_STATFS) {
            tunix_fs_info info;
            if (auto error = vfs::information(node, info))
                return error;
            if (linux_worker)
                return copy_linux_statfs(*process.space, b, info);
            return copy_to(*process.space, b, &info, sizeof(info)) ? 0 : -TU_EFAULT;
        }
        tunix_stat status;
        vfs::stat(*node, status);
        if (access_check) {
            const unsigned mode = unsigned(at ? c : b);
            if (!vfs::permitted(*node->node, authority, mode)) {
                return -TU_EACCES;
            }
            // Device and FIFO streams do not modify the read-only filesystem.
            if ((mode & 2) && (status.st_mode & TU_S_IFMT) != TU_S_IFCHR &&
                (status.st_mode & TU_S_IFMT) != TU_S_IFIFO &&
                (vfs::mount_restrictions(node) & vfs::mount_readonly)) {
                return -TU_EROFS;
            }
            return 0;
        }
        if (linux_worker)
            return copy_linux_stat(*process.space, at ? c : b, status, at && e != 0);
        return copy_to(*process.space, at ? c : b, &status, sizeof(status)) ? 0 : -TU_EFAULT;
    }
    if (operation == TU_GETCWD) {
        char name[TU_PATH_MAX];
        const auto result = vfs::path(current_directory(process), name, sizeof(name), mounts);
        if (result < 0)
            return result;
        if (uint64_t(result) > b)
            return -TU_ERANGE;
        return copy_to(*process.space, a, name, size_t(result)) ? result : -TU_EFAULT;
    }
    if (operation == TU_CLOSE)
        return vfs::close(files, int(a));
    if (operation == TU_CLOSE_RANGE) {
        if (a > UINT32_MAX || b > UINT32_MAX || a > b || (c && c != TU_CLOSE_RANGE_CLOEXEC))
            return -TU_EINVAL;
        if (c)
            vfs::cloexec_range(files, unsigned(a), unsigned(b));
        else
            vfs::close_range(files, unsigned(a), unsigned(b));
        return 0;
    }
    if (operation == TU_DUP)
        return vfs::duplicate(files, int(a), 0, -1, false);
    if (operation == TU_DUP2) {
        if (int(b) < 0)
            return -TU_EBADF;
        return vfs::duplicate(files, int(a), 0, int(b), false);
    }
    if (operation == TU_FCNTL) {
        if (b == TU_F_ADD_SEALS || b == TU_F_GET_SEALS)
            return ipc::memfd_control(int(a), c, b == TU_F_ADD_SEALS);
        if (b == TU_F_GETPIPE_SZ || b == TU_F_SETPIPE_SZ) {
            const bool resize = b == TU_F_SETPIPE_SZ;
            Pin pin{};
            if (const auto error =
                    vfs::get(files, int(a), resize ? TU_RIGHT_SETFL : TU_RIGHT_STAT, pin.file))
                return error;
            return ipc::pipe_capacity(*pin.file, resize, c,
                                      resize && may_administer_machine(process));
        }
        if (b != TU_F_GETLK && b != TU_F_SETLK && b != TU_F_SETLKW)
            return vfs::fcntl(files, int(a), int(b), c);
        Pin pin{};
        if (auto error = vfs::get(files, int(a), TU_RIGHT_LOCK, pin.file))
            return error;
        tunix_flock range{};
        if (!copy_from(*process.space, &range, c, sizeof(range)))
            return -TU_EFAULT;
        range.reserved = range.padding = 0;
        if (auto error = vfs::record_lock(files, int(a), *pin.file,
                                          {process.incarnation, process.pid}, int(b), range))
            return error;
        if (b == TU_F_GETLK && !copy_to(*process.space, c, &range, sizeof(range)))
            return -TU_EFAULT;
        return 0;
    }
    if (operation == TU_FLOCK) {
        if (b > UINT32_MAX)
            return -TU_EINVAL;
        Pin pin{};
        if (auto error = vfs::get(files, int(a), TU_RIGHT_LOCK, pin.file))
            return error;
        return vfs::whole_file_lock(files, int(a), *pin.file, unsigned(b));
    }
    if (operation == TU_FD_RIGHTS_LIMIT)
        return vfs::rights_limit(files, int(a), b);
    if (operation == TU_FD_RIGHTS_GET) {
        uint64_t rights;
        const auto error = vfs::rights_get(files, int(a), rights);
        if (error)
            return error;
        return copy_to(*process.space, b, &rights, sizeof(rights)) ? 0 : -TU_EFAULT;
    }
    uint64_t required;
    switch (operation) {
    case TU_PREAD:
        required = TU_RIGHT_READ | TU_RIGHT_SEEK;
        break;
    case TU_PWRITE:
        required = TU_RIGHT_WRITE | TU_RIGHT_SEEK;
        break;
    case TU_FTRUNCATE:
    case TU_FALLOCATE:
        required = TU_RIGHT_WRITE;
        break;
    case TU_FSYNC:
    case TU_FDATASYNC:
        required = TU_RIGHT_SYNC;
        break;
    case TU_FCHMOD:
    case TU_FCHOWN:
        required = TU_RIGHT_METADATA;
        break;
    case TU_READ:
        required = TU_RIGHT_READ;
        break;
    case TU_WRITE:
        required = TU_RIGHT_WRITE;
        break;
    case TU_IOCTL:
        required = TU_RIGHT_IOCTL;
        break;
    case TU_LSEEK:
        required = TU_RIGHT_SEEK;
        break;
    case TU_GETDENTS:
        required = TU_RIGHT_READDIR;
        break;
    case TU_FCHDIR:
        required = TU_RIGHT_CHDIR;
        break;
    case TU_FSTATFS:
        required = TU_RIGHT_STAT;
        break;
    default:
        return -TU_ENOSYS;
    }
    if (operation == TU_IOCTL && (b == TU_PTY_GRANT || b == TU_PTY_LOCK || b == TU_PTY_OPEN_PEER))
        required |= TU_RIGHT_PTY_PEER;
    Pin pin{};
    vfs::Descriptor description;
    const auto error = vfs::pin_description(files, int(a), required, description);
    pin.file = description.file;
    if (error)
        return error;
    if (operation == TU_FCHDIR || (operation == TU_LSEEK && c == TU_SEEK_END)) {
        if (auto error = refresh_description(process, *pin.file))
            return error;
    }
    if (operation == TU_IOCTL && b == TU_PTY_OPEN_PEER)
        return terminal::pty::open_peer(*pin.file, unsigned(c), description.rights);
    Buffer buffer{*process.space, operation == TU_IOCTL ? c : b};
    vfs::Transfer transfer{&buffer, Buffer::out, Buffer::in};
    if (operation == TU_READ || operation == TU_WRITE || operation == TU_PREAD ||
        operation == TU_PWRITE)
        transfer.resident = Buffer::resident;
    switch (operation) {
    case TU_PREAD:
        return vfs::positioned(*pin.file, transfer, c, d, false);
    case TU_PWRITE:
        transfer.file_size.ceiling = file_size_limit(process);
        return finish(vfs::positioned(*pin.file, transfer, c, d, true), transfer.file_size);
    case TU_FTRUNCATE:
        if (int64_t(b) < 0)
            return -TU_EINVAL;
        transfer.file_size.ceiling = file_size_limit(process);
        return finish(pin.file->node ? vfs::truncate(*pin.file, b, transfer.file_size)
                                     : ipc::shared_resize(*pin.file, b, transfer.file_size),
                      transfer.file_size);
    case TU_FALLOCATE:
        transfer.file_size.ceiling = file_size_limit(process);
        if (d > UINT32_MAX)
            return -TU_EINVAL;
        return finish(
            vfs::allocate(*pin.file, int64_t(b), int64_t(c), transfer.file_size, unsigned(d)),
            transfer.file_size);
    case TU_FSYNC:
    case TU_FDATASYNC:
        return vfs::sync(*pin.file,
                         operation == TU_FDATASYNC ? vfs::SyncIntent::data : vfs::SyncIntent::full);
    case TU_FCHMOD:
    case TU_FCHOWN: {
        if (!pin.file->node)
            return -TU_EINVAL;
        auto authority = credentials(process);
        vfs::Attributes value;
        if (operation == TU_FCHMOD) {
            value.fields = vfs::Attributes::mode_bit;
            value.mode = unsigned(b);
        } else {
            value.fields = vfs::Attributes::owner_bit;
            value.uid = uint32_t(b);
            value.gid = uint32_t(c);
        }
        return vfs::attributes_node(*pin.file->node, value, authority, pin.file->entry, mounts);
    }
    case TU_READ:
        return vfs::read(*pin.file, transfer, c);
    case TU_WRITE:
        transfer.file_size.ceiling = file_size_limit(process);
        return finish(vfs::write(*pin.file, transfer, c), transfer.file_size);
    case TU_IOCTL:
        if (b == TU_FS_IOC_FIEMAP)
            return vfs::file_extents(*pin.file, transfer, description.rights);
        if (b == TU_RENDER_DERIVE)
            return device::render_allocation::derive(*pin.file, transfer, description.rights);
        return vfs::ioctl(*pin.file, b, transfer, c);
    case TU_LSEEK:
        return vfs::seek(*pin.file, int64_t(b), int(c));
    case TU_GETDENTS:
        return vfs::entries(*pin.file, transfer, c, mounts,
                            process.space->abi == ExecutionAbi::linux_x86_64 ? copy_linux_dirent
                                                                             : nullptr);
    case TU_FCHDIR:
        if (!pin.file->node || !vfs::directory(*pin.file->node))
            return -TU_ENOTDIR;
        if (!vfs::permitted(*pin.file->node, credentials(process), 1))
            return -TU_EACCES;
        if (const auto& root = process.filesystem->root;
            root.view() && root.view()->directory_root &&
            !vfs::namespace_beneath(*mounts, root, pin.file->entry))
            return -TU_EXDEV;
        set_directory(process, pin.file->entry);
        return 0;
    case TU_FSTATFS: {
        tunix_fs_info info;
        if (auto error = vfs::information(pin.file->entry, info))
            return error;
        if (process.space->abi == ExecutionAbi::linux_x86_64)
            return copy_linux_statfs(*process.space, b, info);
        return copy_to(*process.space, b, &info, sizeof(info)) ? 0 : -TU_EFAULT;
    }
    default:
        return -TU_ENOSYS;
    }
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#if !__STDC_HOSTED__
#include <kernel/storage_profile.hpp>
#endif
#include <kernel/vfs_mutation.hpp>
#include <kernel/fsnotify.hpp>
#include <kernel/file_extents.hpp>

namespace kernel::vfs {
namespace {
long parent(const Path& base, const char* name, const security::Credentials& credentials,
            bool confined, Path& directory, char* leaf, bool& trailing, MountNamespace* space,
            Walk& walk, bool creating = false) {
    size_t length = 0;
    while (length < TU_PATH_MAX && name[length])
        ++length;
    if (!length)
        return -TU_ENOENT;
    if (length == TU_PATH_MAX)
        return -TU_ENAMETOOLONG;
    trailing = name[length - 1] == '/';
    while (length && name[length - 1] == '/')
        --length;
    size_t start = length;
    while (start && name[start - 1] != '/')
        --start;
    if (length - start > TU_NAME_MAX)
        return -TU_ENAMETOOLONG;
    for (size_t i = start; i < length; ++i)
        leaf[i - start] = name[i];
    leaf[length - start] = 0;
    if (!length || (leaf[0] == '.' && (!leaf[1] || (leaf[1] == '.' && !leaf[2])))) {
        if (!creating)
            return length ? -TU_EINVAL : -TU_EBUSY;
        // Root, "." and ".." already exist if the complete walk succeeds.
        // Resolve them normally so missing ancestors, search rights and
        // capability-mode restrictions take precedence over EEXIST.
        const auto error = resolve_locked(base, name, directory, &credentials, confined, true,
                                          nullptr, nullptr, false, space, &walk);
        return error ? error : -TU_EEXIST;
    }
    char path[TU_PATH_MAX];
    if (!start) {
        path[0] = '.';
        path[1] = 0;
    } else {
        for (size_t i = 0; i < start; ++i)
            path[i] = name[i];
        path[start] = 0;
    }
    auto error = resolve_locked(base, path, directory, &credentials, confined, true, nullptr,
                                nullptr, false, space, &walk);
    if (error)
        return error;
    if (!vfs::directory(*directory))
        return -TU_ENOTDIR;
    if (!permitted(*directory->node, credentials, 1))
        return -TU_EACCES;
    return 0;
}

long writable(const Path& directory, const security::Credentials& credentials) {
    if ((mount_restrictions(directory) & mount_readonly) ||
        !directory->node->mount->filesystem->mutations)
        return -TU_EROFS;
    if (!permitted(*directory->node, credentials, 3))
        return -TU_EACCES;
    tunix_stat status;
    stat(*directory, status);
    return status.st_nlink ? 0 : -TU_ENOENT;
}

long removable(Walk& walk, const Path& directory, const Path& victim,
               const security::Credentials& credentials) {
    if (mountpoint(*victim) || victim.get() == victim->node->mount->root)
        return -TU_EBUSY;
    if (auto error = writable(directory, credentials))
        return error;
    const auto uid = credentials.user.effective;
    if (!uid)
        return 0;
    tunix_stat p;
    stat(*directory, p);
    if (!(p.st_mode & 01000) || uid == p.st_uid)
        return 0;
    // A cached name may outlive its owner's attributes. Refresh only when
    // the sticky-bit decision actually depends on the victim's current UID.
    if (auto error = walk.refresh(victim))
        return error;
    tunix_stat v;
    stat(*victim, v);
    return uid == v.st_uid ? 0 : -TU_EPERM;
}
}

long create_node_locked(const Path& parent, const char* name, uint32_t mode, unsigned mask,
                        const char* target, const security::Credentials& credentials, Path& out,
                        Walk& walk, File* opening, unsigned flags) {
    if (auto error = writable(parent, credentials))
        return error;
    tunix_stat p;
    stat(*parent, p);
    uint32_t gid = p.st_mode & 02000 ? p.st_gid : credentials.group.effective;
    if ((mode & TU_S_IFMT) == TU_S_IFDIR && (p.st_mode & 02000))
        mode |= 02000;
    if (credentials.user.effective && !credentials.member(gid) && (mode & TU_S_IFMT) != TU_S_IFDIR)
        mode &= ~02000u;
    const auto& fs = *parent->node->mount->filesystem;
    long error;
    if (fs.deferred && fs.deferred->change) {
        Change change{Change::create, parent, name};
        change.result = &out;
        change.opening = opening;
        change.flags = flags;
        change.mode = mode;
        change.mask = mask;
        change.target = target;
        error = fs.deferred->change(walk, change, credentials);
    } else if (fs.mutations->create) {
        error = fs.mutations->create(*parent, name, mode, credentials.user.effective, gid, mask,
                                     target, out);
    } else {
        return -TU_ENOTSUP;
    }
    if (!error) {
        if (parent.view())
            out = parent.within(out.get());
        fsnotify::child(*parent->node, out->name,
                        TU_IN_CREATE | (directory(*out) ? TU_IN_ISDIR : 0));
    }
    return error;
}

long create_at(const Path& base, const char* name, uint32_t mode, unsigned mask, const char* target,
               const security::Credentials& credentials, bool confined, MountNamespace* space,
               Path* created) {
    Walk walk(&credentials);
    return walk.run(true, space, base, {}, [&]() -> long {
        Path p, existing, made;
        char leaf[TU_NAME_MAX + 1];
        bool trailing;
        if (auto error =
                parent(base, name, credentials, confined, p, leaf, trailing, space, walk, true))
            return error;
        if (trailing && (mode & TU_S_IFMT) != TU_S_IFDIR)
            return -TU_ENOENT;
        const auto found = walk.lookup(p, leaf, existing);
        if (!found)
            return -TU_EEXIST;
        if (found != -TU_ENOENT)
            return found;
        const auto result =
            create_node_locked(p, leaf, mode, mask, target, credentials, made, walk);
        if (!result && created)
            created->swap(made);
        return result;
    });
}

long remove_at(const Path& base, const char* name, bool directory,
               const security::Credentials& credentials, bool confined, MountNamespace* space) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::vfs_unlink);
#endif
    Walk walk(&credentials);
    return walk.run(true, space, base, {}, [&]() -> long {
        Path p, victim;
        char leaf[TU_NAME_MAX + 1];
        bool trailing;
        if (auto error = parent(base, name, credentials, confined, p, leaf, trailing, space, walk))
            return error;
        if (auto error = walk.lookup(p, leaf, victim))
            return error;
        if (trailing && !vfs::directory(*victim))
            return -TU_ENOTDIR;
        if (auto error = removable(walk, p, victim, credentials))
            return error;
        const auto& fs = *p->node->mount->filesystem;
        if (fs.deferred && fs.deferred->change) {
            if (vfs::directory(*victim) != directory)
                return directory ? -TU_ENOTDIR : -TU_EISDIR;
            if (auto error =
                    fs.deferred->change(walk, {Change::remove, p, leaf, &victim}, credentials))
                return error;
        } else {
            if (!fs.mutations->remove)
                return -TU_ENOTSUP;
            if (auto error = fs.mutations->remove(*p, *victim, directory))
                return error;
        }
        if (!directory)
            fsnotify::inode(*victim->node, TU_IN_ATTRIB);
        // Preserve the canonical directory spelling even for folded FAT lookups.
        if (fsnotify::interested(*p->node, TU_IN_DELETE)) {
            for (unsigned i = 0; (leaf[i] = victim->name[i]); ++i) {
            }
            victim.reset(); // Final unlink can publish DELETE_SELF before the parent event.
            fsnotify::child(*p->node, leaf, TU_IN_DELETE | (directory ? TU_IN_ISDIR : 0));
        }
        return 0;
    });
}

long link_at(const Path& base, const char* name, const Path& new_base, const char* new_name,
             bool follow, const security::Credentials& credentials, bool confined,
             MountNamespace* space) {
    Walk walk(&credentials);
    return walk.run(true, space, base, new_base, [&]() -> long {
        Path source, p, victim, made;
        char leaf[TU_NAME_MAX + 1];
        bool trailing;
        if (auto error = resolve_locked(base, name, source, &credentials, confined, follow, nullptr,
                                        nullptr, false, space, &walk))
            return error;
        if (vfs::directory(*source))
            return -TU_EPERM;
        if (auto error =
                parent(new_base, new_name, credentials, confined, p, leaf, trailing, space, walk))
            return error;
        if (trailing)
            return -TU_ENOENT;
        if (source->node->mount != p->node->mount || source.view() != p.view())
            return -TU_EXDEV;
        if (auto error = writable(p, credentials))
            return error;
        const auto found = walk.lookup(p, leaf, victim);
        if (!found)
            return -TU_EEXIST;
        if (found != -TU_ENOENT)
            return found;
        // Protect privileged executables from unprivileged hard-link attacks.
        tunix_stat status;
        stat(*source, status);
        if (credentials.user.effective && credentials.user.effective != status.st_uid &&
            ((status.st_mode & 06000) || !permitted(*source->node, credentials, 6)))
            return -TU_EPERM;
        const auto& fs = *p->node->mount->filesystem;
        if (fs.deferred && fs.deferred->change) {
            Change change{Change::link, p, leaf, &source};
            change.result = &made;
            if (auto error = fs.deferred->change(walk, change, credentials))
                return error;
        } else {
            if (!fs.mutations->link)
                return -TU_ENOTSUP;
            if (auto error = fs.mutations->link(*p, leaf, *source->node, made))
                return error;
        }
        fsnotify::inode(*source->node, TU_IN_ATTRIB);
        fsnotify::child(*p->node, made->name, TU_IN_CREATE);
        return 0;
    });
}

long rename_at(const Path& base, const char* name, const Path& new_base, const char* new_name,
               const security::Credentials& credentials, bool confined, MountNamespace* space) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::vfs_rename);
#endif
    Walk walk(&credentials);
    return walk.run(true, space, base, new_base, [&]() -> long {
        Path from, to, source, victim;
        char old_leaf[TU_NAME_MAX + 1], new_leaf[TU_NAME_MAX + 1];
        bool old_slash, new_slash;
        if (auto error =
                parent(base, name, credentials, confined, from, old_leaf, old_slash, space, walk))
            return error;
        if (auto error = parent(new_base, new_name, credentials, confined, to, new_leaf, new_slash,
                                space, walk))
            return error;
        if (from->node->mount != to->node->mount || from.view() != to.view())
            return -TU_EXDEV;
        if (auto error = walk.lookup(from, old_leaf, source))
            return error;
        if ((old_slash || new_slash) && !vfs::directory(*source))
            return -TU_ENOTDIR;
        if (auto error = removable(walk, from, source, credentials))
            return error;
        if (auto error = writable(to, credentials))
            return error;
        const auto found = walk.lookup(to, new_leaf, victim);
        if (found && found != -TU_ENOENT)
            return found;
        if (victim)
            if (auto error = removable(walk, to, victim, credentials))
                return error;
        const auto& fs = *from->node->mount->filesystem;
        // The backend edits the retained dentry in place. Save its old alias before
        // commit and distinguish no-op hard-link renames from case-only moves.
        for (unsigned i = 0; (old_leaf[i] = source->name[i]); ++i) {
        }
        if (fs.deferred && fs.deferred->change) {
            Change change{
                Change::rename, from, old_leaf, &source, &to, new_leaf, victim ? &victim : nullptr};
            if (auto error = fs.deferred->change(walk, change, credentials))
                return error;
        } else {
            if (!fs.mutations->rename)
                return -TU_ENOTSUP;
            if (auto error = fs.mutations->rename(*source, *to, new_leaf, victim.get()))
                return error;
        }
        if (victim && victim->node == source->node) {
            size_t i = 0;
            while (old_leaf[i] && old_leaf[i] == source->name[i])
                ++i;
            if (old_leaf[i] == source->name[i])
                return 0;
        }
        fsnotify::moved(*from->node, old_leaf, *to->node, *source, victim.get());
        return 0;
    });
}

static long edit_attributes(Walk& walk, Node& node, const Attributes& value,
                            const security::Credentials& credentials, const Path& alias) {
    if (node.mount->read_only || !node.mount->filesystem->mutations)
        return -TU_EROFS;
    tunix_stat status;
    stat(node, status);
    if ((value.fields & (Attributes::atime_omit | Attributes::mtime_omit)) ==
        (Attributes::atime_omit | Attributes::mtime_omit))
        return 0;
    if (credentials.user.effective && credentials.user.effective != status.st_uid &&
        !((value.fields & Attributes::times_now) && permitted(node, credentials, 2)))
        return -TU_EPERM;
    Attributes requested = value;
    if (credentials.user.effective) {
        if ((value.fields & Attributes::owner_bit) &&
            ((value.uid != UINT32_MAX && value.uid != status.st_uid) ||
             (value.gid != UINT32_MAX && !credentials.member(value.gid))))
            return -TU_EPERM;
        if ((value.fields & Attributes::mode_bit) && !credentials.member(status.st_gid))
            requested.mode &= ~02000u;
    }
    const auto operation = node.mount->filesystem->mutations->attributes;
    if (!operation)
        return -TU_ENOTSUP;
    auto call = [&] { return operation(node, requested); };
    if (auto error = node.mount->filesystem->deferred ? walk.outside(call) : call())
        return error;
    // Linux reports an isolated atime or mtime change as access or modify.
    uint32_t event = TU_IN_ATTRIB;
    if (value.fields & Attributes::atime_omit)
        event = TU_IN_MODIFY;
    if (value.fields & Attributes::mtime_omit)
        event = TU_IN_ACCESS;
    if (alias && alias->node == &node)
        fsnotify::location(alias, event);
    else
        fsnotify::inode(node, event);
    return 0;
}

long attributes_node(Node& node, const Attributes& value, const security::Credentials& credentials,
                     const Path& alias, MountNamespace* space) {
    Walk walk(&credentials);
    return walk.run(true, space, alias, {}, [&]() -> long {
        if (alias && (mount_restrictions(alias) & mount_readonly))
            return -TU_EROFS;
        if (alias)
            if (auto error = walk.refresh(alias))
                return error;
        return edit_attributes(walk, node, value, credentials, alias);
    });
}

long attributes_at(const Path& base, const char* name, const Attributes& value,
                   const security::Credentials& credentials, bool confined, bool follow,
                   MountNamespace* space) {
    Walk walk(&credentials);
    return walk.run(true, space, base, {}, [&]() -> long {
        Path node;
        if (auto error = resolve_locked(base, name, node, &credentials, confined, follow, nullptr,
                                        nullptr, false, space, &walk))
            return error;
        if (mount_restrictions(node) & mount_readonly)
            return -TU_EROFS;
        return edit_attributes(walk, *node->node, value, credentials, node);
    });
}

long truncate_path(const Path& base, const char* name, uint64_t size,
                   const security::Credentials& credentials, MountNamespace* space,
                   FileSizeLimit& limit) {
    // Keep lookup, permission checks and writer admission together as in
    // open(2). The private description then pins both the path and writer
    // lease while truncation runs without holding namespace locks.
    File file;
    Walk walk(&credentials);
    const auto status = walk.run(false, space, base, {}, [&]() -> long {
        if (auto error = resolve_locked(base, name, file.entry, &credentials, false, true, nullptr,
                                        nullptr, false, space, &walk))
            return error;
        file.node = file.entry->node;
        if (directory(*file.node))
            return -TU_EISDIR;
        if ((file.node->mode & TU_S_IFMT) != TU_S_IFREG)
            return -TU_EINVAL; // In particular, never wait for a FIFO reader.
        file.operations = file.node->operations;
        if ((mount_restrictions(file.entry) & mount_readonly) || !file.operations->truncate)
            return -TU_EROFS;
        if (!permitted(*file.node, credentials, 2))
            return -TU_EACCES;
        file.flags = TU_O_WRONLY;
        if (file.operations->open)
            if (auto error = file.operations->open(file, file.flags))
                return error;
        return 0;
    });
    if (status)
        return status;
    long error = 0;
    if (file.operations->open_unlocked)
        error = file.operations->open_unlocked(file, file.flags, credentials);
    if (!error)
        error = truncate(file, size, limit);
    if (file.operations->release)
        file.operations->release(file);
    if (!error)
        fsnotify::location(file.entry, TU_IN_MODIFY);
    return error;
}

long truncate(File& file, uint64_t size, FileSizeLimit& limit) {
    if (size > INT64_MAX)
        return -TU_EINVAL;
    if ((__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE) == TU_O_RDONLY)
        return -TU_EBADF;
    if (!file.node || (file.node->mode & TU_S_IFMT) != TU_S_IFREG)
        return -TU_EINVAL;
    if (mount_restrictions(file.entry) & mount_readonly)
        return -TU_EROFS;
    const auto error =
        file.operations->truncate ? file.operations->truncate(file, size, limit) : -TU_EROFS;
    // Open with O_TRUNC emits its own ordered OPEN, MODIFY pair.
    if (!error && file.notify_close)
        fsnotify::location(file.entry, TU_IN_MODIFY);
    return error;
}

long allocate(File& file, int64_t offset, int64_t length, FileSizeLimit& limit, unsigned mode) {
    if (mode & ~(TU_FALLOC_FL_KEEP_SIZE | TU_FALLOC_FL_PUNCH_HOLE | TU_FALLOC_FL_ZERO_RANGE))
        return -TU_ENOTSUP;
    if ((mode & TU_FALLOC_FL_PUNCH_HOLE) &&
        mode != (TU_FALLOC_FL_KEEP_SIZE | TU_FALLOC_FL_PUNCH_HOLE))
        return -TU_EINVAL;
    if (offset < 0 || length <= 0)
        return -TU_EINVAL;
    if (length > INT64_MAX - offset)
        return -TU_EFBIG;
    if ((__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE) == TU_O_RDONLY)
        return -TU_EBADF;
    tunix_stat status{};
    if (!file.node)
        stat(file, status);
    const auto type = (file.node ? file.node->mode : status.st_mode) & TU_S_IFMT;
    if (type == TU_S_IFIFO)
        return -TU_ESPIPE;
    if (type != TU_S_IFREG)
        return -TU_ENODEV;
    // A memfd is a regular file without a mount or a path to notify.
    if (!file.node)
        return file.operations->allocate
                   ? file.operations->allocate(file, offset, length, limit, mode)
                   : -TU_ENODEV;
    if (mount_restrictions(file.entry) & mount_readonly)
        return -TU_EROFS;
    const auto error = file.operations->allocate
                           ? file.operations->allocate(file, offset, length, limit, mode)
                           : -TU_ENOTSUP;
    if (!error)
        fsnotify::location(file.entry, TU_IN_MODIFY);
    return error;
}

// Linux fs/ioctl.c limits the user array to UINT_MAX bytes. Keep the
// same interface bound without allocating an array proportional to the request.
long file_extents(File& file, Transfer& transfer, uint64_t rights) {
    constexpr auto required = TU_RIGHT_STAT | TU_RIGHT_READ | TU_RIGHT_IOCTL;
    if ((rights & required) != required)
        return -TU_EPERM;
    if (!file.operations->extents)
        return -TU_ENOTTY;
    if ((__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE) == TU_O_WRONLY)
        return -TU_EBADF;
    tunix_fiemap request{};
    if (!transfer.in(transfer.context, 0, &request, sizeof(request)))
        return -TU_EFAULT;
    if (!request.fm_length || request.fm_extent_count > UINT32_MAX / sizeof(tunix_fiemap_extent))
        return -TU_EINVAL;
    request.fm_mapped_extents = 0;
    request.fm_reserved = 0;
    const auto invalid = request.fm_flags & ~(TU_FIEMAP_FLAG_SYNC | TU_FIEMAP_FLAG_XATTR);
    if (invalid) {
        request.fm_flags = invalid;
        return transfer.out(transfer.context, 0, &request, sizeof(request)) ? -TU_FIEMAP_EBADR
                                                                            : -TU_EFAULT;
    }
    if (request.fm_flags & TU_FIEMAP_FLAG_SYNC) {
        if (!(rights & TU_RIGHT_SYNC))
            return -TU_EPERM;
        if (auto error = sync(file, SyncIntent::data))
            return error;
    }
    const auto start = request.fm_start;
    const auto end =
        request.fm_length > UINT64_MAX - start ? UINT64_MAX : start + request.fm_length;
    FileExtents batch{start, end, bool(request.fm_flags & TU_FIEMAP_FLAG_XATTR)};
    auto& total = request.fm_mapped_extents;
    while (!batch.complete) {
        const auto previous = batch.next;
        batch.count = 0;
        if (auto error = file.operations->extents(file, batch))
            return error;
        if (!batch.complete && batch.next <= previous)
            return -TU_EIO;
        // A destination can itself be backed by this file. Every backend
        // lease has ended before any checked copy can fault into the VFS.
        auto count = batch.count;
        if (request.fm_extent_count) {
            if (count > request.fm_extent_count - total)
                count = request.fm_extent_count - total;
            if (count &&
                !transfer.out(transfer.context, sizeof(request) + total * sizeof(batch.results[0]),
                              batch.results, count * sizeof(batch.results[0])))
                return -TU_EFAULT;
        }
        if (count > UINT32_MAX - total)
            return -TU_EOVERFLOW;
        total += count;
        if (request.fm_extent_count && request.fm_extent_count == total)
            break;
    }
    return transfer.out(transfer.context, 0, &request, sizeof(request)) ? 0 : -TU_EFAULT;
}

long sync(File& file, SyncIntent intent) {
    if (file.operations->sync)
        return file.operations->sync(file, intent);
    return file.node && file.node->mount->read_only ? 0 : -TU_EINVAL;
}

long positioned(File& file, Transfer& transfer, size_t size, uint64_t offset, bool writing) {
    if (size > INT64_MAX || offset > INT64_MAX)
        return -TU_EINVAL;
    if ((!file.node && !file.operations->seekable) ||
        (file.node && ((file.node->mode & TU_S_IFMT) == TU_S_IFCHR ||
                       (file.node->mode & TU_S_IFMT) == TU_S_IFIFO)))
        return -TU_ESPIPE;
    if (file.node && directory(*file.node))
        return -TU_EISDIR;
    if (writing && file.node && (mount_restrictions(file.entry) & mount_readonly))
        return -TU_EROFS;
    const auto mode = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE;
    if (mode == (writing ? TU_O_RDONLY : TU_O_WRONLY))
        return -TU_EBADF;
    if (!size)
        return 0;
    auto operation = writing ? file.operations->write_at : file.operations->read_at;
    const auto result = operation ? operation(file, transfer, size, offset) : -TU_ENOTSUP;
    if (result > 0)
        fsnotify::location(file.entry, writing ? TU_IN_MODIFY : TU_IN_ACCESS);
    return result;
}

long append_positioned(File& file, Transfer& transfer, size_t size) {
    if (size > INT64_MAX || !file.node || (file.node->mode & TU_S_IFMT) != TU_S_IFREG)
        return -TU_EINVAL;
    if (mount_restrictions(file.entry) & mount_readonly)
        return -TU_EROFS;
    if ((__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE) == TU_O_RDONLY)
        return -TU_EBADF;
    if (!size)
        return 0;
    auto operation = file.operations->append_at_end;
    const auto result = operation ? operation(file, transfer, size) : -TU_ENOTSUP;
    if (result > 0)
        fsnotify::location(file.entry, TU_IN_MODIFY);
    return result;
}
}

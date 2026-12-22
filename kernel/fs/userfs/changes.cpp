// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "pages.hpp"
#include <kernel/xattr.hpp>

namespace kernel::userfs {
namespace {
using vfs::Change;

// The VFS writer excludes concurrent reservations, but remains available
// throughout the daemon round trip. Only walkers in these directories park.
void reserve(Inode& i, bool busy) {
    __atomic_add_fetch(&i.revision, uint64_t(1), __ATOMIC_RELEASE);
    __atomic_store_n(&i.editing, busy, __ATOMIC_RELEASE);
    if (!busy) {
        expire(i);
        i.edited.wake_all();
    }
}

struct Reservation {
    Volume& v;
    Inode& parent;
    Inode* target;
    bool moving;

    Reservation(Volume& volume, Inode& p, Inode* t, bool move)
        : v(volume), parent(p), target(t), moving(move) {}

    ~Reservation() {
        LockedIrq guard(v.cache_lock);
        if (moving)
            v.moving = nullptr;
        reserve(parent, false);
        if (target)
            reserve(*target, false);
    }
};

bool below(const vfs::Path& path, const vfs::Path& ancestor) {
    for (auto* e = path.get();; e = e->parent) {
        if (e == ancestor.get())
            return true;
        if (e == e->parent)
            return false;
    }
}

struct Creation {
    fuse_entry_out entry;
    fuse_open_out open;
};

long create_or_link(Volume& v, const Change& op, const security::Credentials& who) {
    const auto parent = op.directory->node->inode;
    const auto mode = op.mode & ~(op.mask & 0777);
    const auto type = op.source ? (*op.source)->node->mode & TU_S_IFMT : mode & TU_S_IFMT;
    const auto name = string(op.name);
    Creation result{};
    auto output = Response(result.entry);
    long error;
    Handle* h = nullptr;
    if (op.kind == Change::link) {
        fuse_link_in in{(*op.source)->node->inode};
        error = request(v, FUSE_LINK, parent, {Bytes(in), name}, output, &who);
    } else if (type == TU_S_IFDIR) {
        fuse_mkdir_in in{mode, op.mask};
        error = request(v, FUSE_MKDIR, parent, {Bytes(in), name}, output, &who);
    } else if (type == TU_S_IFLNK) {
        error = request(v, FUSE_SYMLINK, parent, {name, string(op.target)}, output, &who);
    } else if (type == TU_S_IFREG && op.opening) {
        h = create<Handle>();
        if (!h)
            return -TU_ENOMEM;
        const auto flags = open_flags(v, op.flags);
        fuse_create_in in{flags | TU_O_CREAT | (op.flags & TU_O_EXCL), mode, op.mask, 0};
        error = request(v, FUSE_CREATE, parent, {Bytes(in), name}, Response(result), &who);
        if (error == -TU_ENOSYS) {
            // Only an explicit unsupported response permits the legacy
            // MKNOD followed by OPEN. A transport error is indeterminate.
            destroy(h);
            h = nullptr;
            fuse_mknod_in node{mode, 0, op.mask, 0};
            error = request(v, FUSE_MKNOD, parent, {Bytes(node), name}, output, &who);
        } else {
            h->id = result.open.fh;
            h->flags = flags;
            h->open_flags = result.open.open_flags;
        }
    } else {
        return -TU_ENOTSUP; // Never synthesize a device or a socket from daemon data.
    }
    if (error < 0) {
        destroy(h);
        return error;
    }
    if (!result.entry.nodeid || (result.entry.attr.mode & TU_S_IFMT) != type) {
        if (result.entry.nodeid)
            forget(v, result.entry.nodeid, 1);
        error = -TU_EIO;
    } else {
        // READLINK for a newly published symlink must also run without
        // topology exclusion. Other walkers remain behind our reservation.
        error = cache_entry(op.directory, op.name, result.entry, 0, op.result);
    }
    if (h) {
        if (!error) {
            op.opening->context = h;
        } else {
            release_handle(v, result.entry.nodeid, false, {h->id, h->flags, 0, 0});
            destroy(h);
        }
    }
    return error;
}
}

long change(vfs::Walk& walk, const Change& op, const security::Credentials& who) {
    auto& parent = inode(*op.directory->node);
    auto& v = volume(parent.node);
    auto* target = op.destination ? &inode(*(*op.destination)->node) : nullptr;
    if (target == &parent)
        target = nullptr;
    const bool rename = op.kind == Change::rename;
    const bool directory = op.source && vfs::directory(**op.source);
    const bool moving = rename && directory;
    if (rename && op.victim) {
        if ((*op.victim)->node == (*op.source)->node)
            return 0;
        if (vfs::directory(**op.victim) != directory)
            return directory ? -TU_ENOTDIR : -TU_EISDIR;
    }
    if (moving && below(*op.destination, *op.source))
        return -TU_EINVAL;
    {
        LockedIrq guard(v.cache_lock);
        if (v.retired || disconnected(v))
            return -TU_ENOTCONN;
        if (moving && v.moving)
            return walk.retry(vfs::Path(v.moving));
        if (parent.editing)
            return walk.retry(op.directory);
        if (target && target->editing)
            return walk.retry(*op.destination);
        // A refresh racing the writer may have replaced this name between
        // permission checks and reservation. Recheck the exact cached object.
        auto matches = [&](const vfs::Path& path, const char* name, const vfs::Path* expected) {
            auto* entry = v.names.find(*path, name);
            return expected ? entry == expected->get() : !entry || !entry->node;
        };
        if (!matches(op.directory, op.name,
                     rename || op.kind == Change::remove ? op.source : nullptr) ||
            (rename && !matches(*op.destination, op.new_name, op.victim)))
            return -TU_ESTALE;
        if (moving)
            v.moving = op.directory.get();
        reserve(parent, true);
        if (target)
            reserve(*target, true);
    }
    Reservation held(v, parent, target, moving);
    const auto result = walk.outside([&]() -> long {
        if (rename) {
            fuse_rename_in in{(*op.destination)->node->inode};
            return request(v, FUSE_RENAME, parent.node.inode,
                           {Bytes(in), string(op.name), string(op.new_name)}, {}, &who);
        }
        if (op.kind == Change::remove)
            return request(v, directory ? FUSE_RMDIR : FUSE_UNLINK, parent.node.inode,
                           {string(op.name)}, {}, &who);
        return create_or_link(v, op, who);
    });
    if (op.source)
        expire(inode(*(*op.source)->node));
    if (op.victim)
        expire(inode(*(*op.victim)->node));
    if (!result && (rename || op.kind == Change::remove)) {
        if (rename)
            remove_name(*op.destination, op.new_name, op.source);
        else
            remove_name(op.directory, op.name);
    } else if (result) {
        // The name may now exist even when the server's reply was lost.
        LockedIrq guard(v.cache_lock);
        auto invalidate = [&](const vfs::Path& path, const char* name) {
            if (auto* e = v.names.find(*path, name))
                __atomic_store_n(&reinterpret_cast<Name*>(e)->until, uint64_t(0), __ATOMIC_RELEASE);
        };
        invalidate(op.directory, op.name);
        if (rename)
            invalidate(*op.destination, op.new_name);
    }
    return result;
}

long attributes(vfs::Node& n, const vfs::Attributes& values) {
    Writer writer;
    if (auto error = writer.claim(inode(n)))
        return error;
    if (auto error = drain(inode(n)))
        return error;
    using Attr = vfs::Attributes;
    fuse_setattr_in in{};
    if (values.fields & Attr::mode_bit) {
        in.valid |= FATTR_MODE;
        in.mode = (n.mode & TU_S_IFMT) | (values.mode & 07777);
    }
    if (values.fields & Attr::owner_bit) {
        if (values.uid != UINT32_MAX) {
            in.uid = values.uid;
            in.valid |= FATTR_UID;
        }
        if (values.gid != UINT32_MAX) {
            in.gid = values.gid;
            in.valid |= FATTR_GID;
        }
    }
    if (values.fields & Attr::times_bit) {
        if (!(values.fields & Attr::atime_omit)) {
            in.valid |= FATTR_ATIME;
            in.atime = uint64_t(values.atime.tv_sec);
            in.atimensec = unsigned(values.atime.tv_nsec);
        }
        if (!(values.fields & Attr::mtime_omit)) {
            in.valid |= FATTR_MTIME;
            in.mtime = uint64_t(values.mtime.tv_sec);
            in.mtimensec = unsigned(values.mtime.tv_nsec);
        }
    }
    fuse_attr_out out{};
    auto result = request(volume(n), FUSE_SETATTR, n.inode, {Bytes(in)}, Response(out));
    if (result >= 0)
        result = update(inode(n), out.attr, out.attr_valid, out.attr_valid_nsec);
    if (result == -TU_EIO)
        expire(inode(n));
    return result;
}

long xattr(vfs::Node& n, const security::Credentials& who, const vfs::UserAttribute& attr) {
    auto& v = volume(n);
    if (!vfs::permitted(n, who, attr.changes() ? 2 : 4))
        return -TU_EACCES;
    if (attr.changes() && v.mount.read_only)
        return -TU_EROFS;
    using Attr = vfs::UserAttribute;
    char key[TU_XATTR_NAME_MAX + 1]{};
    Bytes name;
    if (attr.name) {
        __builtin_memcpy(key, Attr::prefix, Attr::prefix_bytes);
        __builtin_memcpy(key + Attr::prefix_bytes, attr.name, attr.length);
        name = Bytes(key, Attr::prefix_bytes + attr.length + 1);
    }
    if (attr.operation() == TU_XATTR_REMOVE)
        return request(v, FUSE_REMOVEXATTR, n.inode, {name}, {}, &who);
    if (attr.operation() == TU_XATTR_SET) {
        // SETXATTR_EXT is not negotiated. Its extra fields would shift the name.
        fuse_setxattr_in in{};
        in.size = unsigned(attr.size);
        in.flags = attr.flags & (TU_XATTR_CREATE | TU_XATTR_REPLACE);
        return request(
            v, FUSE_SETXATTR, n.inode,
            {Bytes(&in, FUSE_COMPAT_SETXATTR_IN_SIZE), name, Bytes(attr.buffer, attr.size)}, {},
            &who);
    }
    bool list = attr.operation() == TU_XATTR_LIST;
    if (!list && !attr.size) {
        fuse_getxattr_in in{};
        fuse_getxattr_out out{};
        long result = request(v, FUSE_GETXATTR, n.inode, {Bytes(in), name}, Response(out), &who);
        return result < 0 ? result : out.size > TU_XATTR_SIZE_MAX ? -TU_E2BIG : long(out.size);
    }
    Buffer names;
    if (list && !names.allocate(TU_XATTR_LIST_MAX))
        return -TU_ENOMEM;
    auto bytes = list ? names.size : attr.size;
    fuse_getxattr_in in{unsigned(bytes), 0};
    long result = request(v, list ? FUSE_LISTXATTR : FUSE_GETXATTR, n.inode, {Bytes(in), name},
                          Response(list ? names.bytes : attr.buffer, bytes), &who);
    if (result <= 0 || !list)
        return result;
    // Filter the provider's list even on a size probe. Non-user namespaces
    // cannot appear through the native user.* interface.
    size_t copied = 0;
    for (size_t pos = 0; pos < size_t(result);) {
        size_t end = pos;
        while (end < size_t(result) && names.bytes[end])
            ++end;
        if (end == size_t(result) || end == pos || end - pos > TU_XATTR_NAME_MAX)
            return -TU_EIO;
        unsigned matched = 0;
        while (matched < Attr::prefix_bytes && pos + matched < end &&
               names.bytes[pos + matched] == Attr::prefix[matched])
            ++matched;
        if (matched == Attr::prefix_bytes && end - pos > matched) {
            size_t nbytes = end - pos + 1;
            if (attr.size) {
                if (copied + nbytes > attr.size)
                    return -TU_ERANGE;
                __builtin_memcpy(attr.buffer + copied, names.bytes + pos, nbytes);
            }
            copied += nbytes;
        }
        pos = end + 1;
    }
    return long(copied);
}
}

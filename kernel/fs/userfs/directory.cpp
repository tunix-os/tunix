// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"

namespace kernel::userfs {
namespace {
// Validate all rows before a cursor can escape. Accept opaque positive
// offsets. A rewind or fault restarts at the VFS committed cookie.
long fill(vfs::File& file, Handle& h, uint64_t cookie) {
    auto& n = *file.node;
    auto& v = volume(n);
    if (!h.entries.bytes) {
        // One ordinary filesystem read-ahead window per active directory,
        // independent of the smaller VFS copy batch.
        size_t bytes = v.channel.max_read;
        if (bytes > 64 * 1024)
            bytes = 64 * 1024;
        if (!h.entries.allocate(bytes))
            return -TU_ENOMEM;
    }
    h.end = h.cursor = 0;
    h.next = cookie;
    fuse_read_in in{};
    in.fh = h.id;
    in.offset = cookie;
    in.size = unsigned(h.entries.size);
    // As in Linux fs/fuse/readdir.c, prime attributes at the start, then
    // ask for more only when the client actually looks up names. A plain
    // directory scan must not instantiate an inode for every row.
    const auto flags = v.channel.negotiated;
    h.plus = !h.plain && (flags & FUSE_DO_READDIRPLUS);
    if (h.plus && (flags & FUSE_READDIRPLUS_AUTO))
        h.plus = __atomic_exchange_n(&inode(n).advise_plus, false, __ATOMIC_RELAXED) || !cookie;
    auto observed = clock::now();
    auto revision = __atomic_load_n(&inode(n).revision, __ATOMIC_ACQUIRE);
    long result = request(v, h.plus ? FUSE_READDIRPLUS : FUSE_READDIR, n.inode, {Bytes(in)},
                          Response(h.entries.bytes, h.entries.size));
    if (result == -TU_ENOSYS && h.plus) {
        h.plain = true;
        h.plus = false;
        result = request(v, FUSE_READDIR, n.inode, {Bytes(in)},
                         Response(h.entries.bytes, h.entries.size));
    }
    if (result <= 0)
        return result;
    const auto prefix = h.plus ? sizeof(fuse_entry_out) : 0;
    size_t cursor = 0;
    while (cursor < size_t(result)) {
        auto left = size_t(result) - cursor;
        if (left < prefix + FUSE_NAME_OFFSET)
            return -TU_EIO;
        auto* p = h.entries.bytes + cursor;
        auto& d = *reinterpret_cast<const fuse_dirent*>(p + prefix);
        if (!d.namelen || d.namelen > TU_NAME_MAX || left < prefix + FUSE_DIRENT_SIZE(&d) ||
            !d.off || d.off > INT64_MAX || d.off == cookie || d.type > 15 ||
            contains(d.name, d.namelen, 0) || contains(d.name, d.namelen, '/'))
            return -TU_EIO;
        cookie = d.off;
        if (h.plus) {
            auto& entry = *reinterpret_cast<const fuse_entry_out*>(p);
            bool dot = d.name[0] == '.' && (d.namelen == 1 || (d.namelen == 2 && d.name[1] == '.'));
            if (!dot && entry.nodeid) {
                // Directory enumeration must not force a READLINK for every
                // symlink. Return its lookup credit and resolve it on demand.
                if ((entry.attr.mode & TU_S_IFMT) == TU_S_IFLNK) {
                    forget(v, entry.nodeid, 1);
                } else {
                    char name[TU_NAME_MAX + 1];
                    __builtin_memcpy(name, d.name, d.namelen);
                    name[d.namelen] = 0;
                    cache_entry(file.entry, name, entry, revision, nullptr, observed);
                }
            }
        }
        cursor += prefix + FUSE_DIRENT_SIZE(&d);
    }
    h.end = cursor;
    return result;
}
}

long enumerate(vfs::File& file, int64_t position, tunix_dirent* records, size_t capacity) {
    auto& h = handle(file);
    if (position < 0)
        return -TU_EINVAL;
    if (h.next != uint64_t(position) || h.cursor == h.end)
        if (auto error = fill(file, h, uint64_t(position)); error <= 0)
            return error;
    auto prefix = h.plus ? sizeof(fuse_entry_out) : 0;
    size_t count = 0;
    while (count < capacity && h.cursor < h.end) {
        auto* p = h.entries.bytes + h.cursor;
        auto& d = *reinterpret_cast<const fuse_dirent*>(p + prefix);
        auto& out = records[count++];
        out.d_ino = d.ino;
        if (h.plus) {
            auto id = reinterpret_cast<const fuse_entry_out*>(p)->nodeid;
            if (id)
                out.d_ino = id;
        }
        out.d_off = int64_t(d.off);
        out.d_type = uint8_t(d.type);
        out.d_reclen = sizeof(out);
        __builtin_memcpy(out.d_name, d.name, d.namelen);
        out.d_name[d.namelen] = 0;
        h.next = d.off;
        h.cursor += prefix + FUSE_DIRENT_SIZE(&d);
    }
    return long(count);
}
}

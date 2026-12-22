// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "pages.hpp"

namespace kernel::userfs {
long Writer::enter(Inode& i) {
    if (serving(volume(i.node)))
        return -TU_EDEADLK;
    auto idle = [](void* p) {
        return !__atomic_load_n(&static_cast<Inode*>(p)->writing, __ATOMIC_ACQUIRE);
    };
    while (__atomic_exchange_n(&i.writing, true, __ATOMIC_ACQUIRE))
        if (wait_event(i.writers, idle, &i) != thread::WaitResult::ready)
            return -TU_EINTR;
    return 0;
}

long Writer::claim(Inode& i) {
    if (auto e = enter(i))
        return e;
    owner = &i;
    return 0;
}

void Writer::leave(Inode& i) {
    __atomic_store_n(&i.writing, false, __ATOMIC_RELEASE);
    i.writers.wake_one();
}

Writer::~Writer() {
    if (owner)
        leave(*owner);
}

long read_provider(vfs::File& file, uint64_t offset, void* buffer, size_t length) {
    auto& h = handle(file);
    fuse_read_in in{};
    in.fh = h.id;
    in.flags = h.flags;
    in.offset = offset;
    in.size = unsigned(length);
    return request(volume(*file.node), FUSE_READ, file.node->inode, {Bytes(in)},
                   Response(buffer, length));
}

namespace {
long prepare(vfs::File& file, unsigned flags, const security::Credentials& credentials) {
    if (file.context)
        return attach_pages(file); // CREATE returned the already opened handle.
    auto& n = *file.node;
    auto& v = volume(n);
    const bool dir = vfs::directory(n);
    Writer writer;
    if (flags & TU_O_TRUNC) {
        if (auto error = writer.claim(inode(n)))
            return error;
        if (auto error = drain(inode(n)))
            return error;
    }
    auto* h = create<Handle>();
    if (!h)
        return -TU_ENOMEM;
    fuse_open_in in{};
    in.flags = open_flags(v, flags);
    if (flags & TU_O_TRUNC) {
        if (!(v.channel.negotiated & FUSE_ATOMIC_O_TRUNC)) {
            fuse_setattr_in attr{};
            attr.valid = FATTR_SIZE;
            fuse_attr_out out{};
            long error =
                request(v, FUSE_SETATTR, n.inode, {Bytes(attr)}, Response(out), &credentials);
            if (error < 0) {
                if (error == -TU_EIO)
                    uncertain(inode(n));
                destroy(h);
                return error;
            }
            // SETATTR already committed, independently of the following OPEN.
            if (auto e = update(inode(n), out.attr, out.attr_valid, out.attr_valid_nsec)) {
                uncertain(inode(n));
                destroy(h);
                return e;
            }
        } else {
            in.flags |= TU_O_TRUNC;
        }
    }
    fuse_open_out out{};
    long result = request(v, dir ? FUSE_OPENDIR : FUSE_OPEN, n.inode, {Bytes(in)}, Response(out),
                          &credentials);
    if (result < 0) {
        if ((in.flags & TU_O_TRUNC) && result == -TU_EIO)
            uncertain(inode(n));
        destroy(h);
        return result;
    }
    h->id = out.fh;
    h->open_flags = out.open_flags;
    h->flags = in.flags & ~TU_O_TRUNC;
    file.context = h;
    if (in.flags & TU_O_TRUNC) {
        auto& i = inode(n);
        Guard guard(i.metadata);
        if (auto error = invalidate(i, 0, UINT64_MAX / page + 1, 0))
            return error;
        n.bytes = 0;
        expire(i);
    }
    return attach_pages(file);
}

void release(vfs::File& file) {
    if (!file.context)
        return;
    auto& h = handle(file);
    fuse_release_in in{};
    in.fh = h.id;
    in.flags = h.flags;
    auto& n = *file.node;
    if (h.tracked) {
        auto& i = inode(n);
        Guard guard(i.metadata);
        --(file.direct_io ? i.direct : i.cached);
    }
    release_handle(volume(n), n.inode, vfs::directory(n), in);
    destroy(&h);
}

long flush_pages(vfs::File& file) {
    auto& i = inode(*file.node);
    if (!writeback(volume(i.node)) || !pages(i))
        return 0;
    Writer writer;
    if (auto error = writer.claim(i))
        return error;
    return drain(i);
}

long flush(vfs::File& file) {
    if (auto error = flush_pages(file))
        return error;
    auto& n = *file.node;
    auto& h = handle(file);
    if (vfs::directory(n) || (h.open_flags & FOPEN_NOFLUSH))
        return 0;
    fuse_flush_in in{};
    in.fh = h.id;
    long result = request(volume(n), FUSE_FLUSH, n.inode, {Bytes(in)});
    return result == -TU_ENOSYS ? 0 : result;
}

long fence(vfs::File& file, vfs::SyncIntent intent) {
    auto& n = *file.node;
    fuse_fsync_in in{};
    in.fh = handle(file).id;
    in.fsync_flags = intent == vfs::SyncIntent::data ? FUSE_FSYNC_FDATASYNC : 0;
    const auto result =
        request(volume(n), vfs::directory(n) ? FUSE_FSYNCDIR : FUSE_FSYNC, n.inode, {Bytes(in)});
    return result == -TU_ENOSYS ? 0 : result;
}

long sync(vfs::File& file, vfs::SyncIntent intent) {
    if (auto error = flush_pages(file))
        return error;
    return fence(file, intent);
}

long read_at(vfs::File& file, vfs::Transfer& transfer, size_t size, uint64_t offset) {
    if (!size)
        return 0;
    auto& n = *file.node;
    auto& v = volume(n);
    if (disconnected(v))
        return -TU_ENOTCONN;
    if (!file.direct_io) {
        if (auto e = refresh_data(file))
            return e;
        return cached_read(file, transfer, size, offset);
    }
    Buffer buffer;
    if (!buffer.allocate(size < v.channel.max_read ? size : v.channel.max_read, &v.buffers))
        return -TU_ENOMEM;
    size_t done = 0;
    while (done < size) {
        const size_t bytes = size - done < buffer.size ? size - done : buffer.size;
        long count = read_provider(file, offset + done, buffer.bytes, bytes);
        if (count < 0)
            return done ? long(done) : count;
        if (count && !transfer.out(transfer.context, done, buffer.bytes, size_t(count)))
            return done ? long(done) : -TU_EFAULT;
        done += size_t(count);
        if (size_t(count) < bytes)
            break;
    }
    return long(done);
}

long read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    int64_t position;
    if (!vfs::position_begin(file, position))
        return -TU_EINTR;
    auto result = read_at(file, transfer, bytes, uint64_t(position));
    vfs::position_end(file, result > 0 ? position + result : position);
    return result;
}

long transfer_write(vfs::File& file, vfs::Transfer& transfer, size_t size, uint64_t offset) {
    if (!size)
        return 0;
    auto& n = *file.node;
    auto& v = volume(n);
    auto& h = handle(file);
    if (v.mount.read_only)
        return -TU_EROFS;
    if (!transfer.file_size.limit_write(offset, size))
        return -TU_EFBIG;
    if (offset > INT64_MAX || size > INT64_MAX - offset)
        return -TU_EFBIG;
    if (writeback(v)) {
        if (!file.direct_io)
            return buffered_write(file, transfer, size, offset);
        if (auto error = drain(inode(n)))
            return error;
    }
    Buffer buffer;
    if (!buffer.allocate(size < v.channel.max_write ? size : v.channel.max_write, &v.buffers))
        return -TU_ENOMEM;
    size_t done = 0;
    while (done < size) {
        fuse_write_in in{};
        in.fh = h.id;
        in.flags = h.flags;
        in.offset = offset + done;
        in.size = unsigned(size - done < buffer.size ? size - done : buffer.size);
        if (!transfer.in(transfer.context, done, buffer.bytes, in.size))
            return done ? long(done) : -TU_EFAULT;
        fuse_write_out out{};
        auto result = request(v, FUSE_WRITE, n.inode, {Bytes(in), Bytes(buffer.bytes, in.size)},
                              Response(out));
        if (result < 0 || out.size > in.size || !out.size) {
            if (result == -TU_EIO || result >= 0)
                uncertain(inode(n));
            return done ? long(done) : result < 0 ? result : -TU_EIO;
        }
        done += out.size;
        {
            auto& i = inode(n);
            Guard guard(i.metadata);
            if (offset + done > n.bytes)
                n.bytes = offset + done;
            expire(i);
            uint64_t first = in.offset / page;
            uint64_t last = (offset + done - 1) / page;
            if (invalidate(i, first, last - first + 1, n.bytes))
                return long(done);
        }
        if (out.size < in.size)
            break;
    }
    return long(done);
}

long write_locked(vfs::File& file, vfs::Transfer& transfer, size_t size, uint64_t offset) {
    const auto count = transfer_write(file, transfer, size, offset);
    const auto mode = __atomic_load_n(&file.flags, __ATOMIC_RELAXED) & TU_O_SYNC;
    if (count > 0 && mode) {
        if (auto error = drain(inode(*file.node)))
            return error;
        auto intent = mode == TU_O_SYNC ? vfs::SyncIntent::full : vfs::SyncIntent::data;
        if (auto error = fence(file, intent))
            return error;
    }
    return count;
}

long write_at(vfs::File& file, vfs::Transfer& transfer, size_t size, uint64_t offset) {
    Writer writer;
    if (auto error = writer.claim(inode(*file.node)))
        return error;
    return write_locked(file, transfer, size, offset);
}

long write(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    int64_t position;
    if (!vfs::position_begin(file, position))
        return -TU_EINTR;
    Writer writer;
    auto result = writer.claim(inode(*file.node));
    if (!result) {
        int64_t offset = position;
        if (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_APPEND) {
            Guard lock(inode(*file.node).metadata);
            offset = int64_t(file.node->bytes);
        }
        result = write_locked(file, transfer, bytes, uint64_t(offset));
        if (result > 0)
            position = offset + result;
    }
    vfs::position_end(file, position);
    return result;
}

long truncate(vfs::File& file, uint64_t size, vfs::FileSizeLimit& limit) {
    auto& n = *file.node;
    Writer writer;
    if (auto error = writer.claim(inode(n)))
        return error;
    if (auto error = drain(inode(n)))
        return error;
    tunix_stat st;
    vfs::stat(n, st);
    if (size > INT64_MAX || !limit.allow_growth(st.st_size, size))
        return -TU_EFBIG;
    fuse_setattr_in in{};
    in.valid = FATTR_SIZE | FATTR_FH;
    in.size = size;
    in.fh = handle(file).id;
    fuse_attr_out out{};
    auto result = request(volume(n), FUSE_SETATTR, n.inode, {Bytes(in)}, Response(out));
    if (result >= 0)
        result = update(inode(n), out.attr, out.attr_valid, out.attr_valid_nsec);
    if (result == -TU_EIO)
        uncertain(inode(n));
    return result;
}
}

const vfs::Operations operations{.read = read,
                                 .write = write,
                                 .ioctl = nullptr,
                                 .release = release,
                                 .truncate = truncate,
                                 .sync = sync,
                                 .read_at = read_at,
                                 .write_at = write_at,
                                 .open_unlocked = prepare,
                                 .flush = flush};

long information(const vfs::Node& n, tunix_fs_info& out) {
    fuse_statfs_out stats{};
    auto result = request(volume(n), FUSE_STATFS, n.inode, {}, Response(stats));
    if (result < 0)
        return result;
    auto& s = stats.st;
    out.block_bytes = s.bsize ? s.bsize : page;
    out.fragment_bytes = s.frsize ? s.frsize : out.block_bytes;
    out.blocks = s.blocks;
    out.blocks_free = s.bfree;
    out.blocks_available = s.bavail;
    out.inodes = s.files;
    out.inodes_available = out.inodes_free = s.ffree;
    out.name_max = s.namelen && s.namelen < TU_NAME_MAX ? s.namelen : TU_NAME_MAX;
    __builtin_memcpy(out.type, "fuse", 5);
    return 0;
}
}

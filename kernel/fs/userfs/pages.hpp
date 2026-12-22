// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "internal.hpp"
#include <kernel/file_pages.hpp>

namespace kernel::userfs {
/** One lazy logical cache per inode. No fake sector addresses or shadow
 * provider cache. Source owns the same reverse mappings, reclaim and frame
 * pins as a local file, while the provider supplies whole byte ranges. */
struct Pages {
    task_resource::Ticket charge;
    file_pages::Source source;
    file_pages::Pager pager;
    // A dirty inode retains exactly one write-capable handle, including after
    // the original fd closes. The volume's cache lock protects these links.
    vfs::File* writer = nullptr;
    Pages *previous = nullptr, *next = nullptr;
    uint64_t dirty_epoch = 0;
    uint64_t modified = 0; ///< UTC nanoseconds of the latest buffered edit while dirty.
    bool flight = false;   ///< At most one contiguous snapshot in flight per inode.
    thread::WaitQueue completed;
    uint64_t generation = 1; ///< Invalidates in-flight fills without holding locks across RPC.
};

struct SharedPages {
    Pages& pages;
    unsigned token;

    explicit SharedPages(Pages& p) : pages(p) {
        p.pager.gate.lock_shared(token);
    }

    ~SharedPages() {
        pages.pager.gate.unlock_shared(token);
    }

    SharedPages(const SharedPages&) = delete;
};

struct ExclusivePages {
    Pages& pages;

    explicit ExclusivePages(Pages& p) : pages(p) {
        p.pager.gate.lock();
    }

    ~ExclusivePages() {
        pages.pager.gate.unlock();
    }

    ExclusivePages(const ExclusivePages&) = delete;
};

inline Pages* pages(const Inode& i) {
    auto* source = __atomic_load_n(&i.node.file_source, __ATOMIC_ACQUIRE);
    return source ? static_cast<Pages*>(source->context) : nullptr;
}

inline bool writeback(const Volume& v) {
    return !v.mount.read_only && (v.channel.negotiated & FUSE_WRITEBACK_CACHE);
}

inline unsigned open_flags(const Volume& v, unsigned flags) {
    flags &= TU_O_ACCMODE | TU_O_APPEND | TU_O_NONBLOCK | TU_O_SYNC;
    if (writeback(v)) {
        // The kernel resolves append and fills partial pages even for WRONLY.
        flags &= ~TU_O_APPEND;
        if ((flags & TU_O_ACCMODE) == TU_O_WRONLY)
            flags = (flags & ~TU_O_ACCMODE) | TU_O_RDWR;
    }
    return flags;
}

inline bool dirty(const Pages& p) {
    return __atomic_load_n(&p.source.cache.dirty_pages, __ATOMIC_ACQUIRE);
}

long attach_pages(vfs::File&);
void enable_writeback(Pages&, Volume&);
long populate(vfs::File&, uint64_t first, size_t bytes, bool predict = true);
/// Caller owns the logical writer reservation. No locks are held across waits.
long drain(Inode&);
long buffered_write(vfs::File&, vfs::Transfer&, size_t, uint64_t offset);
void release_pages(Inode&);
/// Caller owns inode metadata when changing the logical size.
long invalidate(Inode&, uint64_t first, uint64_t count, uint64_t size = UINT64_MAX);
long cached_read(vfs::File&, vfs::Transfer&, size_t, uint64_t offset);
long read_provider(vfs::File&, uint64_t offset, void*, size_t);
}

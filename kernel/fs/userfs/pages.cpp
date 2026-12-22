// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "pages.hpp"
#include <kernel/debug.hpp>
#include <kernel/tuning.hpp>
#include <kernel/user_memory.hpp>

namespace kernel::userfs {
namespace {
constexpr uint64_t all_pages = UINT64_MAX / page + 1;

bool reclaim(void* context, uint64_t index, bool age) {
    auto& p = *static_cast<Pages*>(context);
    if (!p.pager.gate.try_lock())
        return false;
    auto& source = p.source;
    unsigned removed = 0;
    if (!source.closed && !cache::has_dirty(source.cache, index, 1) &&
        !user::revoke_file(source, index, 1, user::FileRevoke::reclaim, age)) {
        cache::invalidate(source.cache, index, 1, 0, false, false, false, &removed);
        if (removed)
            cache::evicted(source.cache, index);
    }
    p.pager.gate.unlock();
    return removed != 0;
}

// Provider reads can cover more pages than a single cache transition. Split
// only the local publication. A mixed cold/resident window falls back to
// individual missing pages and never overwrites a competing fill or writer.
long publish(cache::Object& object, uint64_t first, unsigned count, const uint8_t* input) {
    cache::ReadBatch batch;
    auto error = batch.prepare(object, first, count);
    if (!error && batch.lock()) {
        for (unsigned i = 0; i < count; ++i)
            __builtin_memcpy(batch.data(i), input + i * page, page);
        batch.finish(true);
        return 0;
    }
    batch.finish(false);
    if (error && error != -TU_EAGAIN)
        return error;
    if (count == 1) {
        cache::Lease hit;
        return cache::acquire_resident(object, first, hit);
    }
    for (unsigned i = 0; i < count; ++i) {
        cache::Lease hit;
        if (!cache::acquire_resident(object, first + i, hit))
            continue;
        if (auto e = publish(object, first + i, 1, input + i * page))
            return e;
    }
    return 0;
}

}

long populate(vfs::File& file, uint64_t first, size_t wanted, bool predict) {
    auto& p = *pages(inode(*file.node));
    auto& v = volume(*file.node);
    auto& s = p.source;
    uint64_t generation;
    const auto offset = first * page;
    size_t demand, bytes;
    {
        SharedPages guard(p);
        if (offset >= s.size)
            return -TU_ENXIO;
        cache::Lease lease;
        auto error = cache::acquire_resident(s.cache, first, lease);
        if (error != -TU_EAGAIN)
            return error;
        generation = p.generation;
        auto limit = v.channel.max_read;
        // An unaligned max_read never publishes a partly initialized page.
        bytes = size_t(limit) / page * page;
        if (bytes > wanted)
            bytes = (wanted + page - 1) / page * page;
        if (bytes > s.size - offset)
            bytes = s.size - offset;
        demand = bytes;
        // Let a sequential reader amortize the provider round trip without
        // queuing speculative RPCs. Hot reads never take the stream lock.
        if (predict && bytes < limit && bytes % page == 0) {
            auto extra = unsigned(tuning::get(tuning::readahead_pages));
            if (extra > v.channel.max_readahead / page)
                extra = v.channel.max_readahead / page;
            if (extra > (limit - bytes) / page)
                extra = (limit - bytes) / page;
            if (extra) {
                auto& h = handle(file);
                LockedIrq lock(h.stream_lock);
                bytes += h.stream.merge_miss(offset, offset + bytes, s.size, extra) * page;
            }
        }
    }
    Buffer buffer;
    if (!buffer.allocate((bytes + page - 1) / page * page, &v.buffers)) {
        if (demand == bytes || !buffer.allocate(demand, &v.buffers))
            return -TU_ENOMEM;
        bytes = demand;
    }
    auto got = read_provider(file, offset, buffer.bytes, bytes);
    // A failure on a later page cannot turn a readable prefix into EIO.
    if (got == -TU_EIO && bytes != demand) {
        bytes = demand;
        got = read_provider(file, offset, buffer.bytes, demand);
    }
    if (got < 0)
        return got;
    const size_t count = (bytes + page - 1) / page;
    if (size_t(got) < count * page)
        __builtin_memset(buffer.bytes + got, 0, count * page - size_t(got));

    cache::grow_for_demand();
    for (size_t i = 0; i < count;) {
        auto width = unsigned(count - i > cache::io_pages ? cache::io_pages : count - i);
        long error;
        {
            SharedPages guard(p);
            // All callers recheck residency under the gate. An invalidated
            // fill is a cache miss there, separate from a provider EAGAIN.
            if (p.generation != generation)
                return 0;
            error = publish(s.cache, first + i, width, buffer.bytes + i * page);
        }
        if (!error) {
            i += width;
            continue;
        }
        // Managed entries need their owner's consent for eviction. Drop the
        // gate so this very inode can revoke a cold mapping, then reuse the
        // existing reply. Never discard a provider read just to free a slot.
        if (error != -TU_EAGAIN)
            return i ? 0 : error;
        if (i)
            break;
        if (!cache::reclaim(cache::capacity))
            return -TU_ENOMEM;
    }
    return 0;
}

namespace {
long fault(vfs::File& file, uint64_t index) {
    if (disconnected(volume(*file.node)))
        return -TU_ENOTCONN;
    if (auto e = refresh_data(file))
        return e;
    return populate(file, index, page);
}

// A resident transfer uses the same prevalidated, nonfaulting scalar copy
// as disk I/O. Fallback copies to private scratch before a normal user fault.
long resident(Pages& p, uint64_t offset, size_t wanted, vfs::Transfer& transfer, size_t done,
              Buffer& scratch, bool& staged) {
    SharedPages guard(p);
    if (offset >= p.source.size)
        return 0;
    size_t n = wanted < p.source.size - offset ? wanted : p.source.size - offset;
    const auto within = unsigned(offset % page);
    if (n > cache::io_pages * page - within)
        n = cache::io_pages * page - within;
    auto count = unsigned((within + n + page - 1) / page);
    cache::ResidentBatch batch;
    auto error = batch.acquire(p.source.cache, offset / page, count);
    if (error == -TU_EAGAIN && count > 1) {
        n = page - within;
        error = batch.acquire(p.source.cache, offset / page, 1);
    }
    if (error)
        return error;
    if (transfer.resident) {
        error = batch.transfer(transfer, done, within, n);
        if (error != -TU_EAGAIN)
            return error ? error : long(n);
    }
    if (!scratch.bytes)
        return -TU_ENOBUFS;
    staged = true;
    if (auto e = batch.read(within, scratch.bytes, n))
        return e;
    return long(n);
}
}

long attach_pages(vfs::File& file) {
    handle(file).sync_cursor = volume(*file.node).budget.errors.sample();
    if (vfs::directory(*file.node))
        return 0;
    auto& i = inode(*file.node);
    auto flags = handle(file).open_flags;
    file.direct_io = flags & FOPEN_DIRECT_IO;
    Guard guard(i.metadata);
    if (writeback(volume(i.node))) {
        // A single inode cannot have two authorities for the same bytes.
        // In particular, never invalidate dirty pages to admit a direct alias.
        if (file.direct_io ? i.cached : i.direct)
            return -TU_EBUSY;
        ++(file.direct_io ? i.direct : i.cached);
        handle(file).tracked = true;
    }
    if (!file.direct_io && !i.node.file_source) {
        auto* p = create<Pages>();
        if (!p)
            return -TU_ENOMEM;
        auto& source = p->source;
        source.node = &i.node;
        source.context = p;
        source.size = i.node.bytes;
        source.pager = &p->pager;
        p->pager.populate = fault;
        auto& cache = source.cache;
        cache.managed = true;
        cache.context = p;
        cache.destroy = [](cache::Object* o) { destroy(static_cast<Pages*>(o->context)); };
        auto& v = volume(i.node);
        if (writeback(v))
            enable_writeback(*p, v);
        cache.reclaim_page = reclaim;
        // No cache fallback may issue a daemon request while holding a lease.
        cache.read = [](void*, uint64_t, void*) -> long { return -TU_EAGAIN; };
        __atomic_store_n(&i.node.file_source, &source, __ATOMIC_RELEASE);
    }
    if (writeback(volume(i.node)) && !file.direct_io)
        return 0; // The local cache is authoritative even across concurrent OPENs.
    if (file.direct_io || !(flags & FOPEN_KEEP_CACHE))
        return invalidate(i, 0, all_pages);
    return 0;
}

long invalidate(Inode& i, uint64_t first, uint64_t count, uint64_t size) {
    auto* p = pages(i);
    if (!p)
        return 0;
    ExclusivePages guard(*p);
    auto& source = p->source;
    if (dirty(*p))
        return -TU_EBUSY;
    ++p->generation;
    if (size < source.size)
        if (auto error = user::revoke_file(source, size, 0, user::FileRevoke::truncate))
            return error;
    if (auto error = user::revoke_file(source, first, count, user::FileRevoke::invalidate))
        return error;
    if (auto error = cache::invalidate(source.cache, first, count, 0, true, false, true))
        return error;
    if (size != UINT64_MAX)
        source.size = size;
    return 0;
}

void release_pages(Inode& i) {
    if (auto* p = pages(i)) {
        auto& cache = p->source.cache;
        {
            ExclusivePages guard(*p);
            p->source.closed = true;
            if (cache.mappings.count() ||
                cache::invalidate(cache, 0, all_pages, 0, false, true, true))
                debug::panic("userfs", "live page at final inode retirement");
        }
        // A pressure scan may still hold a selection pin. It checks closed
        // under the gate before consulting the now-dead node.
        cache::release(&cache);
    }
}

long cached_read(vfs::File& file, vfs::Transfer& transfer, size_t size, uint64_t offset) {
    auto& p = *pages(inode(*file.node));
    Buffer scratch;
    size_t done = 0;
    while (done < size) {
        bool staged = false;
        auto result = resident(p, offset + done, size - done, transfer, done, scratch, staged);
        if (result == -TU_ENOBUFS && !scratch.bytes) {
            auto bytes = size < cache::io_pages * page ? size : cache::io_pages * page;
            if (!scratch.allocate(bytes, &volume(*file.node).buffers))
                return done ? long(done) : -TU_ENOMEM;
            continue;
        }
        if (result == -TU_EAGAIN) {
            const auto at = offset + done;
            auto error = populate(file, at / page, size - done + at % page);
            if (error)
                return done ? long(done) : error == -TU_ENXIO ? 0 : error;
            continue;
        }
        if (result <= 0)
            return done ? long(done) : result;
        if (staged && !transfer.out(transfer.context, done, scratch.bytes, size_t(result)))
            return done ? long(done) : -TU_EFAULT;
        done += size_t(result);
    }
    return long(done);
}
}

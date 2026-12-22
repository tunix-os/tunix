// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "pages.hpp"
#include <kernel/user_memory.hpp>
#include <kernel/vfs_mutation.hpp>
#include "../../proc/user_internal.hpp"

namespace kernel::userfs {
namespace {
// Async snapshots share the same dirty indexes, pressure budgets and error
// state as disk files. The global flusher never waits on an arbitrary daemon.
struct Flight {
    task_resource::Ticket charge;
    vfs::File* file = nullptr;
    cache::WritebackBatch batch;
    Buffer snapshot;
    fuse_write_in input{};
    fuse_write_out output{};
};

long failure(const Pages& p) {
    return __atomic_load_n(&p.source.cache.failure, __ATOMIC_ACQUIRE);
}

// Gate -> volume cache_lock. No last puts under either. The extra reference
// held by an in-flight WRITE survives even a concurrent connection abort.
long remember(Pages& p, vfs::File& file) {
    auto& v = volume(*file.node);
    uint64_t now;
    if (clock::realtime(now))
        __atomic_store_n(&p.modified, now, __ATOMIC_RELEASE);
    LockedIrq lock(v.cache_lock);
    if (disconnected(v))
        return -TU_ENOTCONN;
    if (!p.writer) {
        vfs::retain_file(file);
        p.writer = &file;
        p.dirty_epoch = ++v.dirty_epoch;
        p.previous = v.dirty_tail;
        (p.previous ? p.previous->next : v.dirty) = &p;
        v.dirty_tail = &p;
    }
    return 0;
}

vfs::File* unlink(Volume& v, Pages& p) {
    auto* file = p.writer;
    if (file) {
        (p.previous ? p.previous->next : v.dirty) = p.next;
        (p.next ? p.next->previous : v.dirty_tail) = p.previous;
        p.writer = nullptr;
        p.previous = p.next = nullptr;
    }
    return file;
}

void finish(Flight& f, long error) {
    auto& i = inode(*f.file->node);
    auto& p = *pages(i);
    vfs::File* drop = nullptr;
    {
        Guard metadata(i.metadata);
        ExclusivePages guard(p);
        // A GETATTR sampled while this snapshot was in flight may still
        // report the old EOF. Fence that observation before cleaning pages.
        if (error != -TU_EAGAIN)
            expire(i);
        f.batch.finish(error);
        // Keep a volume-wide error sequence even after a failed file
        // leaves the dirty list or loses its last name. Other files remain
        // writable. Only the affected inode gets a sticky cache failure.
        if (error && error != -TU_EAGAIN)
            volume(i.node).budget.errors.record(error);
        if (failure(p) || !dirty(p)) {
            auto& v = volume(*f.file->node);
            LockedIrq lock(v.cache_lock);
            drop = unlink(v, p);
        }
        __atomic_store_n(&p.flight, false, __ATOMIC_RELEASE);
    }
    p.completed.wake_all();
    auto* file = f.file;
    destroy(&f); // The retained handle keeps the buffer pool alive.
    vfs::put(drop);
    vfs::put(file);
}

void completed(void* context, long result) {
    auto& f = *static_cast<Flight*>(context);
    // A short, malformed or indeterminate WRITE cannot be replayed. EAGAIN
    // only permits cache retry when the transport refused the submission.
    auto error = result < 0 && result != -TU_EAGAIN            ? result
                 : result < 0 || f.output.size != f.input.size ? -TU_EIO
                                                               : 0;
    finish(f, error);
}

long prepare(Pages& p, Flight& f) {
    auto& source = p.source;
    auto& v = volume(*source.node);
    auto count = unsigned(v.channel.max_write / page);
    if (count > cache::write_io_pages)
        count = cache::write_io_pages;
    if (auto e = f.batch.claim(source.cache, count, nullptr, true))
        return e;
    const auto first = f.batch.page(0);
    const size_t size = f.batch.count() * page;
    if (!f.snapshot.allocate(size, &v.buffers))
        return -TU_ENOMEM;
    if (auto e = user::revoke_file(source, first, f.batch.count(), user::FileRevoke::write_protect))
        return e;
    if (auto e = f.batch.capture(f.snapshot.bytes))
        return e;
    {
        LockedIrq lock(v.cache_lock);
        if (!p.writer || disconnected(v))
            return -TU_ENOTCONN;
        f.file = p.writer;
        vfs::retain_file(*f.file);
    }
    auto& h = handle(*f.file);
    f.input.fh = h.id;
    f.input.flags = h.flags;
    f.input.write_flags = FUSE_WRITE_CACHE;
    f.input.offset = first * page;
    auto remaining = source.size - f.input.offset;
    f.input.size = unsigned(remaining < size ? remaining : size);
    __atomic_store_n(&p.flight, true, __ATOMIC_RELEASE);
    return 0;
}

long start(Pages& p, bool background) {
    if (background ? !p.pager.gate.try_lock() : !p.pager.gate.lock())
        return -TU_EAGAIN;
    long error = failure(p);
    Flight* f = nullptr;
    if (!error && !p.source.closed && !p.flight && dirty(p)) {
        f = create<Flight>();
        error = f ? prepare(p, *f) : -TU_ENOMEM;
        if (f && error) {
            f->batch.finish(-TU_EAGAIN);
            destroy(f);
            f = nullptr;
        }
    }
    p.pager.gate.unlock();
    if (f) {
        auto& node = *f->file->node;
        error = submit_write(volume(node), node.inode,
                             {Bytes(f->input), Bytes(f->snapshot.bytes, f->input.size)},
                             Response(f->output), f, completed);
        if (error)
            finish(*f, -TU_EAGAIN);
    }
    return error;
}

// Faults can dirty pages just as quickly as write(). Use the same device
// watermarks, before taking the page gate or reserving publication credits.
void balance(Pages& p, unsigned pages) {
    if (auto delay = cache::dirty_delay(p.source.cache, pages)) {
        start(p, true);
        thread::sleep_until(clock::now() + delay);
    }
}

struct Credits {
    cache::Object& object;
    unsigned count = 0, token = 0;

    long reserve(unsigned pages) {
        auto error = cache::begin_shared_publication(object, pages, token);
        if (!error)
            count = pages;
        return error;
    }

    ~Credits() {
        if (count)
            cache::end_shared_publication(object, count, token);
    }
};

// VM holds the gate through writable PTE installation. A concurrent drain
// excludes new writable faults until its protected snapshot has retired.
long writable(vfs::File& file, uint64_t index, cache::FramePin& frame) {
    auto& i = inode(*file.node);
    auto& p = *pages(i);
    Credits credits{p.source.cache};
    if (auto e = credits.reserve(1))
        return e;
    cache::Lease lease;
    if (auto e = cache::acquire_resident(p.source.cache, index, lease))
        return e;
    if (!lease.writable())
        return -TU_EIO;
    if (auto e = remember(p, file))
        return e;
    expire(i);
    return lease.pin_frame(frame) ? 0 : -TU_ENOMEM;
}

// Complete-page writes never issue READ. The caller splits unaligned head
// and tail pages, so an error here cannot hide a partially published prefix.
long replace(cache::Object& cache, uint64_t first, const uint8_t* data, unsigned count) {
    cache::ReplacementPin pins[cache::io_pages];
    cache::ReplacementPin* batch[cache::io_pages];
    uint64_t keys[cache::io_pages];
    const void* input[cache::io_pages];
    for (unsigned j = 0; j < count; ++j) {
        keys[j] = first + j;
        input[j] = data + page * j;
        batch[j] = &pins[j];
    }
    if (auto error = cache::prepare_replacements(cache, keys, batch, count))
        return error;
    auto error = cache::publish_replacements(cache, batch, input, count);
    cache::release_replacements(batch, count);
    return error;
}

long store(vfs::File& file, uint64_t offset, uint8_t* data, size_t length) {
    auto& i = inode(*file.node);
    auto& p = *pages(i);
    auto& source = p.source;
    const auto first = offset / page;
    const bool partial = length < page;
    cache::grow_for_demand();
    Guard meta(i.metadata);
    ExclusivePages guard(p);
    if (disconnected(volume(i.node)))
        return -TU_ENOTCONN;
    unsigned count = partial ? 1u : unsigned(length / page);
    Credits credits{source.cache};
    if (auto error = credits.reserve(count))
        return error;
    long error;
    if (partial && first * page < source.size) {
        cache::Lease existing;
        if ((error = cache::acquire_resident(source.cache, first, existing)))
            return error;
        auto* target = existing.writable();
        if (!target)
            return -TU_EIO;
        __builtin_memcpy(target + offset % page, data, length);
    } else {
        if (partial) {
            auto within = offset % page;
            __builtin_memmove(data + within, data, length);
            __builtin_memset(data, 0, within);
            __builtin_memset(data + within + length, 0, page - within - length);
        }
        if ((error = replace(source.cache, first, data, count)))
            return error;
    }
    if (offset + length > source.size)
        i.node.bytes = source.size = offset + length;
    expire(i);
    ++p.generation;
    return remember(p, file);
}
}

void enable_writeback(Pages& p, Volume& v) {
    auto& c = p.source.cache;
    c.writable = true;
    c.budget_parent = &v.budget;
    c.queue_writeback = [](void* context) { start(*static_cast<Pages*>(context), true); };
    // The VM's existing admission hooks run before taking its topology
    // lock. Serialize a shared write fault with append/truncate/flush rather
    // than busy-retrying a fault behind an outstanding provider operation.
    p.source.enter = [](void* ctx, bool writer, uint64_t&) -> long {
        if (!writer)
            return 0;
        auto& pages = *static_cast<Pages*>(ctx);
        if (auto error = Writer::enter(inode(*pages.source.node)))
            return error;
        balance(pages, 1);
        return 0;
    };
    p.source.leave = [](void* ctx, bool writer, uint64_t) {
        if (writer)
            Writer::leave(inode(*static_cast<Pages*>(ctx)->source.node));
    };
    p.pager.dirty = writable;
}

void abort_writes(Volume& v) {
    // No further publication or background selection can succeed. Existing
    // mappings keep their own pins until withdrawal, and the final inode put
    // discards any unwritten dirty data. Never resend it after a restart.
    cache::poison(v.budget, -TU_ENOTCONN);
    for (;;) {
        vfs::File* file;
        {
            LockedIrq lock(v.cache_lock);
            if (!v.dirty)
                return;
            file = unlink(v, *v.dirty);
        }
        vfs::put(file);
    }
}

long drain(Inode& i) {
    auto* p = pages(i);
    if (!p || !p->source.cache.queue_writeback)
        return 0;
    auto idle = [](void* arg) {
        return !__atomic_load_n(&static_cast<Pages*>(arg)->flight, __ATOMIC_ACQUIRE);
    };
    for (;;) {
        if (auto e = failure(*p))
            return e;
        if (disconnected(volume(i.node)))
            return -TU_ENOTCONN;
        if (idle(p) && !dirty(*p))
            return 0;
        if (auto e = start(*p, false))
            return e;
        if (wait_event(p->completed, idle, p) != thread::WaitResult::ready)
            return -TU_EINTR;
    }
}

long synchronize(const vfs::Node& node, vfs::File* description) {
    auto& v = volume(node);
    auto* task = user::current_task();
    // A system sync from a daemon or another login must not create a
    // circular dependency or exercise an unrelated user's provider.
    if (!task || !task->process || !allowed(v, user::credentials(*task->process)))
        return description ? -TU_EACCES : 0;
    if (serving(v))
        return description ? -TU_EDEADLK : 0;
    if (disconnected(v))
        return -TU_ENOTCONN;
    auto& cursor =
        description && description->context ? handle(*description).sync_cursor : v.sync_cursor;
    uint64_t epoch;
    {
        LockedIrq lock(v.cache_lock);
        epoch = v.dirty_epoch;
    }
    for (;;) {
        vfs::File* file;
        {
            LockedIrq lock(v.cache_lock);
            if (!v.dirty || v.dirty->dirty_epoch > epoch)
                break;
            file = v.dirty->writer;
            vfs::retain_file(*file);
        }
        const auto error = vfs::sync(*file, vfs::SyncIntent::full);
        vfs::put(file);
        if (error) {
            v.budget.errors.observe(cursor);
            return error;
        }
    }
    fuse_syncfs_in in{};
    const auto error = request(v, FUSE_SYNCFS, FUSE_ROOT_ID, {Bytes(in)});
    const auto delayed = v.budget.errors.observe(cursor);
    return error == -TU_ENOSYS || !error ? delayed : error;
}

long buffered_write(vfs::File& file, vfs::Transfer& transfer, size_t size, uint64_t offset) {
    auto& i = inode(*file.node);
    Buffer b;
    constexpr size_t window = cache::io_pages * page;
    if (!b.allocate(size < page ? page : size > window ? window : size, &volume(i.node).buffers))
        return -TU_ENOMEM;
    size_t done = 0;
    while (done < size) {
        auto pos = offset + done;
        auto length = size - done < b.size ? size - done : b.size;
        if (pos % page && length > page - pos % page)
            length = page - pos % page;
        if (length > page)
            length -= length % page;
        if (!transfer.in(transfer.context, done, b.bytes, length))
            return done ? long(done) : -TU_EFAULT;
        // Only internal cache admission can be retried below. Propagate a
        // provider's EAGAIN when reading the rest of a partial page.
        if (length < page) {
            auto read = populate(file, pos / page, page, false);
            if (read && read != -TU_ENXIO)
                return done ? long(done) : read;
        }
        balance(*pages(i), unsigned((length + page - 1) / page));
        auto error = store(file, pos, b.bytes, length);
        if (error == -TU_EAGAIN) {
            if (dirty(*pages(i)))
                error = drain(i);
            else if (cache::writeback_step() || cache::reclaim(1))
                error = 0;
            if (!error) {
                thread::yield();
                continue;
            }
        }
        if (error)
            return done ? long(done) : error;
        done += length;
    }
    return long(done);
}
}

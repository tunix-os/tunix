// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#include "../../proc/user_internal.hpp"
#include <kernel/debug.hpp>
#include <kernel/memory.hpp>
#include <kernel/frame_cache.hpp>

namespace kernel::userfs {
/** A parked caller owns its request and all payload storage. Once selected for
 * a copy the caller cannot leave until the provider syscall releases that pin.
 * No caller address, kernel pointer or unchecked length crosses the boundary. */
struct Call {
    ObjectNode identity;
    Call *previous = nullptr, *next = nullptr;
    fuse_in_header header{};
    Payload input;
    Response output;
    thread::WaitQueue completion;
    SpinLock publication;
    long result = 0;
    bool issued = false, copying = false, complete = false;

    // Only unsolicited one-way work owns heap storage. Final inode release
    // must never wait for the daemon or borrow data from a disappearing node.
    struct Notice* notice = nullptr;
};

struct Notice {
    task_resource::Ticket charge;
    Call call;
    void* context = nullptr;
    void (*completed)(void*, long) = nullptr;

    union {
        fuse_forget_in forget;
        fuse_release_in release;
        fuse_interrupt_in interrupt;
    };
};

// Queue removal transfers the copy pin to this function. Avoid invoking
// the scheduler or retiring a write while holding a channel-wide lock.
static void publish(Call* call) {
    if (!call)
        return;
    if (auto* n = call->notice) {
        if (n->completed)
            n->completed(n->context, call->result);
        destroy(n);
    } else {
        LockedIrq guard(call->publication);
        __atomic_store_n(&call->complete, true, __ATOMIC_RELEASE);
        call->completion.wake_one(thread::WakePlacement::handoff);
    }
}

struct Slot {
    task_resource::Ticket charge;
    ObjectNode index;
    user::SharedCharge* account = nullptr;
    user::workload::Reservation backing;
    user::Space* space = nullptr;
    uint64_t* frames = nullptr;
    size_t pages = 0;
    uintptr_t address = 0;
    bool busy = false;

    ~Slot() {
        if (address && !user::revoke_service_mapping(*space, address, this))
            debug::panic("userfs", "lost provider mapping");
        if (frames) {
            for (size_t i = 0; i < pages && frames[i]; ++i)
                memory::release_frame(frames[i]);
            memory::deallocate(frames);
        }
        backing.retire();
        if (account)
            user::release_wired_pages(*account, pages);
        if (space)
            user::release_space(*space);
    }

    /// Bounds are established once from kernel state before a scatter copy.
    void copy(size_t offset, const void* buffer, size_t size, bool to_provider) {
        auto* data = static_cast<const uint8_t*>(buffer);
        while (size) {
            auto* target = reinterpret_cast<void*>(memory::direct_base + frames[offset / page] +
                                                   offset % page);
            size_t chunk = page - offset % page;
            if (chunk > size)
                chunk = size;
            if (to_provider)
                __builtin_memcpy(target, data, chunk);
            else
                __builtin_memcpy(const_cast<uint8_t*>(data), target, chunk);
            data += chunk;
            offset += chunk;
            size -= chunk;
        }
    }

    void put(size_t& offset, Bytes b) {
        copy(offset, b.data, b.size, true);
        offset += b.size;
    }

    void get(size_t offset, void* p, size_t bytes) {
        copy(offset, p, bytes, false);
    }
};

namespace {
long map(Volume& v, user::Process& p, uintptr_t output) {
    // A worker gets one payload plus a page for the largest request header.
    // The VM owns fork isolation and TLB retirement. Charge the same wired
    // page budgets as other native service mappings.
    const size_t pages = size_t(v.options.max_pages) + 1;
    auto* slot = create<Slot>(sizeof(Slot) + pages * sizeof(uint64_t));
    if (!slot)
        return -TU_ENOMEM;
    auto fail = [&](long error) {
        destroy(slot);
        return error;
    };
    slot->pages = pages;
    slot->account = user::reserve_wired_pages(v.uid, pages);
    if (!slot->account || !slot->backing.acquire(p.controller, pages * page,
                                                 user::workload::wired | user::workload::ipc))
        return fail(-TU_ENOMEM);
    slot->frames = static_cast<uint64_t*>(memory::allocate_zeroed(pages, sizeof(uint64_t)));
    if (!slot->frames)
        return fail(-TU_ENOMEM);
    for (size_t i = 0; i < pages; ++i) {
        slot->frames[i] = memory::allocate_frame();
        if (!slot->frames[i])
            return fail(-TU_ENOMEM);
        __builtin_memset(reinterpret_cast<void*>(memory::direct_base + slot->frames[i]), 0, page);
    }
    slot->space = p.space;
    user::retain_space(*p.space);
    // A provider starting a helper must not copy megabytes of zeroes at
    // fork. Share the VM's private per-child discard frames for stale VAs.
    if (!user::prepare_stream_close(*p.space))
        return fail(-TU_ENOMEM);
    slot->address = user::reserve_stream_pages(*p.space, slot->frames, pages, slot);
    if (!slot->address || !user::activate_service_buffer(*p.space, slot->address, slot))
        return fail(-TU_ENOMEM);
    const tunix_userfs_slot result{slot->address, pages * page};
    if (!user::copy_to(*p.space, output, &result, sizeof(result)))
        return fail(-TU_EFAULT);
    {
        LockedIrq guard(v.channel.slot_lock);
        if (!disconnected(v)) {
            v.channel.slots.insert(slot->index, slot->address, slot);
            ++v.channel.stats.slots;
            return 0;
        }
    }
    return fail(-TU_ENODEV);
}

// Readiness is a level. The wait predicate never nests the channel lock
// inside the wait queue lock. Initialization is itself a readable request.
void update(Channel& c) {
    __atomic_store_n(&c.ready,
                     c.dead || c.stopped || (c.initialized ? c.first != nullptr : !c.initializing),
                     __ATOMIC_RELEASE);
}

bool readable(void* context) {
    auto& v = *static_cast<Volume*>(context);
    return __atomic_load_n(&v.channel.ready, __ATOMIC_ACQUIRE) || disconnected(v);
}

void notify(Channel& c, bool all = false) {
    if (all)
        c.events.wake_all();
    else
        c.events.wake_one(thread::WakePlacement::handoff);
    c.poll.notify();
}

void unlink(Channel& c, Call& call) {
    if (call.previous)
        call.previous->next = call.next;
    else
        c.first = call.next;
    if (call.next)
        call.next->previous = call.previous;
    else
        c.last = call.previous;
    --c.stats.waiting;
    update(c);
}

// Caller holds the channel lock. The result remains pinned through publish().
Call* finish(Channel& c, Call& call, long result) {
    if (call.issued) {
        c.issued.remove(call.identity);
        --c.stats.outstanding;
    } else {
        unlink(c, call);
    }
    call.result = result;
    call.copying = true;
    return &call;
}

long queue(Volume& v, Call& call, unsigned opcode, uint64_t node,
           const security::Credentials* credentials) {
    auto& c = v.channel;
    const size_t capacity = (size_t(v.options.max_pages) + 1) * page;
    size_t length = sizeof(call.header);
    const auto add = [&](Bytes bytes) {
        if (bytes.size > capacity - length)
            return false;
        length += bytes.size;
        return true;
    };
    if (!add(call.input.fixed) || !add(call.input.data) || !add(call.input.extra) ||
        call.output.maximum > capacity - sizeof(fuse_out_header))
        return -TU_E2BIG;
    // Reclaim, writeback and final put can run on behalf of a different
    // process. Never attribute asynchronous work to that incidental thread.
    // Use the mount identity and pid 0, with authority from the retained fh.
    auto* task = call.notice ? nullptr : user::current_task();
    auto* p = task ? task->process : nullptr;
    // A provider cannot synchronously resolve its own dependencies. In
    // particular, don't let a one-thread daemon fault back into itself.
    if (!call.notice && serving(v))
        return -TU_EDEADLK;
    security::Credentials snapshot;
    if (!credentials && p) {
        snapshot = user::credentials(*p);
        credentials = &snapshot;
    }
    auto& h = call.header;
    h.len = unsigned(length);
    h.opcode = opcode;
    h.nodeid = node;
    h.uid = credentials ? credentials->user.effective : v.uid;
    h.gid = credentials ? credentials->group.effective : v.gid;
    h.pid = task ? task->tid : 0;
    {
        LockedIrq guard(c.lock);
        if (disconnected(v) || c.stopped)
            return -TU_ENOTCONN;
        if (c.serial == UINT64_MAX)
            return -TU_EOVERFLOW;
        h.unique = ++c.serial;
        call.previous = c.last;
        if (c.last)
            c.last->next = &call;
        else
            c.first = &call;
        c.last = &call;
        ++c.stats.waiting;
        auto pending = c.stats.waiting + c.stats.outstanding;
        if (pending > c.stats.peak)
            c.stats.peak = pending;
        update(c);
    }
    notify(c);
    return 0;
}

void post(Volume& v, Notice* n, unsigned opcode, uint64_t node, Bytes payload) {
    n->call.notice = n;
    n->call.input.fixed = payload;
    if (auto error = queue(v, n->call, opcode, node, nullptr)) {
        destroy(n);
        if (error != -TU_ENOTCONN)
            stop(v.channel);
    }
}

// Losing a RELEASE or FORGET would leak provider state for the lifetime
// of the connection. Fail the channel if we cannot even queue retirement.
// A final put can hold a namespace lease, so only signal the workers here.
Notice* retirement(Volume& v) {
    if (disconnected(v))
        return nullptr;
    auto* n = create<Notice>();
    if (!n)
        stop(v.channel);
    return n;
}

unsigned supported(const Volume& v) {
    unsigned flags = FUSE_BIG_WRITES | FUSE_MAX_PAGES | FUSE_ASYNC_READ | FUSE_ATOMIC_O_TRUNC |
                     FUSE_DO_READDIRPLUS | FUSE_READDIRPLUS_AUTO | FUSE_PARALLEL_DIROPS |
                     FUSE_AUTO_INVAL_DATA;
    if (v.options.flags & TU_UF_WRITEBACK)
        flags |= FUSE_WRITEBACK_CACHE;
    return flags;
}

long init(Volume& v, Slot& slot) {
    fuse_in_header h{};
    fuse_init_in in{};
    h.len = sizeof(h) + sizeof(in);
    h.unique = 1;
    h.opcode = FUSE_INIT;
    h.uid = v.uid;
    h.gid = v.gid;
    in.major = FUSE_KERNEL_VERSION;
    in.minor = protocol_minor;
    in.max_readahead = v.options.max_pages * page;
    in.flags = supported(v);
    size_t offset = 0;
    slot.put(offset, Bytes(h));
    slot.put(offset, Bytes(in));
    return h.len;
}

long initialized(Volume& v, Slot& slot, const fuse_out_header& h) {
    auto& c = v.channel;
    fuse_init_out out{};
    if (!h.error && h.len == sizeof(h) + sizeof(out))
        slot.get(sizeof(h), &out, sizeof(out));
    {
        LockedIrq guard(c.lock);
        if (!c.initializing || c.initialized || disconnected(v))
            return -TU_ENOENT;
        c.initializing = false;
        if (out.major == 7 && out.minor >= 31 && out.max_write >= page) {
            auto pages = v.options.max_pages;
            if ((out.flags & FUSE_MAX_PAGES) && out.max_pages && pages > out.max_pages)
                pages = out.max_pages;
            if (!(out.flags & FUSE_MAX_PAGES) && pages > 32)
                pages = 32; // Pre-MAX_PAGES FUSE 7 wire limit.
            auto bytes = unsigned(pages * page);
            c.max_write = out.max_write < bytes ? out.max_write : bytes;
            c.max_read =
                v.options.max_read && v.options.max_read < bytes ? v.options.max_read : bytes;
            c.max_readahead = out.max_readahead < bytes ? out.max_readahead : bytes;
            c.negotiated = out.flags & supported(v);
            __atomic_store_n(&c.initialized, true, __ATOMIC_RELEASE);
            update(c);
        } else {
            c.stopped = true;
        }
    }
    if (c.initialized) {
        notify(c, true);
        return h.len;
    }
    disconnect(v);
    return -TU_EPROTO;
}

long receive(Volume& v, Slot& slot, size_t capacity) {
    auto& c = v.channel;
    Call* call = nullptr;
    for (;;) {
        {
            LockedIrq guard(c.lock);
            if (disconnected(v) || c.stopped)
                return -TU_ENODEV;
            if (!c.initialized && !c.initializing) {
                if (capacity < sizeof(fuse_in_header) + sizeof(fuse_init_in))
                    return -TU_EINVAL;
                c.initializing = true;
                update(c);
                break;
            }
            if (c.initialized && c.first) {
                call = c.first;
                if (call->header.len > capacity)
                    return -TU_EINVAL;
                unlink(c, *call);
                call->issued = call->copying = true;
                c.issued.insert(call->identity, call->header.unique, call);
                ++c.stats.outstanding;
                ++c.stats.submissions;
                c.stats.input_bytes += call->header.len;
                switch (call->header.opcode) {
                case FUSE_LOOKUP:
                    ++c.stats.lookups;
                    break;
                case FUSE_READ:
                    ++c.stats.reads;
                    break;
                case FUSE_WRITE:
                    ++c.stats.writes;
                    break;
                case FUSE_FORGET:
                    ++c.stats.forgets;
                    break;
                }
                break;
            }
        }
        auto result = wait_event(c.events, readable, &v);
        if (result != thread::WaitResult::ready)
            return -TU_EINTR;
    }
    if (!call)
        return init(v, slot);
    size_t offset = 0;
    slot.put(offset, Bytes(call->header));
    slot.put(offset, call->input.fixed);
    slot.put(offset, call->input.data);
    slot.put(offset, call->input.extra);
    Call* dispose = nullptr;
    {
        LockedIrq guard(c.lock);
        call->copying = false;
        // FORGET has no completion. Interrupts can receive EAGAIN, but
        // clients have already stopped waiting and cannot be replayed.
        if (call->header.opcode == FUSE_FORGET || call->header.opcode == FUSE_INTERRUPT ||
            disconnected(v))
            dispose = finish(c, *call, -TU_ENOTCONN);
    }
    publish(dispose);
    return long(offset);
}

long reply(Volume& v, Slot& slot, size_t length) {
    if (length < sizeof(fuse_out_header) || length > slot.pages * page)
        return -TU_EINVAL;
    // Read each scalar once into private memory before it is used as a
    // pointer offset or a length. Payload validation belongs to the opcode.
    fuse_out_header h;
    slot.get(0, &h, sizeof(h));
    auto& c = v.channel;
    size_t size = length - sizeof(h);
    if (!h.unique) {
        if (h.len != length || h.error <= 0 || size > page)
            return -TU_EINVAL;
        auto* buf = memory::allocate(size ? size : 1);
        if (!buf)
            return -TU_ENOMEM;
        slot.get(sizeof(h), buf, size);
        auto result = notification(v, h.error, buf, size);
        memory::deallocate(buf);
        return result < 0 ? result : long(length);
    }
    // Once an issued ID can be identified, even a malformed completion
    // must resolve it. A library returning EINVAL may never retry the reply.
    const bool header_valid =
        h.len == length && h.error <= 0 && h.error >= -4095 && (!h.error || !size);
    if (h.unique == 1) {
        if (!header_valid)
            h.error = -TU_EPROTO;
        return initialized(v, slot, h);
    }
    Call* call;
    {
        LockedIrq guard(c.lock);
        auto* node = c.issued.find(h.unique);
        if (!node)
            return -TU_ENOENT;
        call = static_cast<Call*>(node->object);
        if (call->copying)
            return -TU_EBUSY;
        call->copying = true;
    }
    const bool valid =
        header_valid && (h.error || (size >= call->output.minimum && size <= call->output.maximum));
    if (valid && size)
        slot.get(sizeof(h), call->output.data, size);
    Call* dispose;
    {
        LockedIrq guard(c.lock);
        ++c.stats.completions;
        c.stats.output_bytes += length;
        dispose = finish(c, *call, !valid ? -TU_EIO : h.error ? long(h.error) : long(size));
    }
    publish(dispose);
    return valid ? long(length) : -TU_EINVAL;
}
}

long submit_write(Volume& v, uint64_t node, Payload input, Response output, void* context,
                  void (*completed)(void*, long)) {
    auto* n = create<Notice>();
    if (!n)
        return -TU_ENOMEM;
    n->call.notice = n;
    n->call.input = input;
    n->call.output = output;
    n->context = context;
    n->completed = completed;
    auto error = queue(v, n->call, FUSE_WRITE, node, nullptr);
    if (error)
        destroy(n);
    return error;
}

thread::WaitResult wait_event(thread::WaitQueue& queue, thread::WaitQueue::Predicate ready,
                              void* argument) {
    if (ready(argument))
        return thread::WaitResult::ready;
    user::InterruptWait registration(queue);
    return queue.wait(ready, argument, UINT64_MAX, true);
}

bool serving(Volume& v) {
    auto* task = user::current_task();
    return task && task->process &&
           task->process->incarnation == __atomic_load_n(&v.provider, __ATOMIC_ACQUIRE);
}

long request(Volume& v, unsigned opcode, uint64_t node, Payload input, Response output,
             const security::Credentials* credentials) {
    Call call;
    call.input = input;
    call.output = output;
    if (auto error = queue(v, call, opcode, node, credentials))
        return error;
    auto& c = v.channel;
    auto done = [](void* p) {
        return __atomic_load_n(&static_cast<Call*>(p)->complete, __ATOMIC_ACQUIRE);
    };
    wait_event(call.completion, done, &call);
    bool issued = false;
    for (;;) {
        if (done(&call)) {
            // The last access to this caller's stack is wake_one(), which
            // can still be running even if the completion was observed.
            LockedIrq guard(call.publication);
            return call.result;
        }
        {
            LockedIrq guard(c.lock);
            if (!call.copying) {
                issued = call.issued;
                finish(c, call, -TU_EINTR);
                break;
            }
        }
        // Only a bounded kernel copy or its publication is outstanding.
        // No daemon progress is necessary to release that reference.
        thread::yield();
    }
    if (!issued)
        return -TU_EINTR;
    if (auto* n = create<Notice>()) {
        n->interrupt.unique = call.header.unique;
        post(v, n, FUSE_INTERRUPT, 0, Bytes(n->interrupt));
    }
    // The server may already have acted. Do not invite automatic syscall
    // restart for operations whose outcome the kernel can no longer know.
    switch (opcode) {
    case FUSE_READ:
    case FUSE_GETATTR:
    case FUSE_READLINK:
    case FUSE_READDIR:
    case FUSE_STATFS:
    case FUSE_GETXATTR:
    case FUSE_LISTXATTR:
        return -TU_EINTR;
    default:
        return -TU_EIO;
    }
}

void forget(Volume& v, uint64_t node, uint64_t references) {
    if (!references)
        return;
    if (auto* n = retirement(v)) {
        n->forget.nlookup = references;
        post(v, n, FUSE_FORGET, node, Bytes(n->forget));
    }
}

void release_handle(Volume& v, uint64_t node, bool directory, const fuse_release_in& handle) {
    if (auto* n = retirement(v)) {
        n->release = handle;
        post(v, n, directory ? FUSE_RELEASEDIR : FUSE_RELEASE, node, Bytes(n->release));
    }
}

void publication_changed(vfs::Mount& mount) {
    if (!mount.published_views) {
        auto& v = volume(mount);
        __atomic_store_n(&v.detached, true, __ATOMIC_RELEASE);
        notify(v.channel, true);
    }
}

void stop(Channel& c) {
    {
        LockedIrq guard(c.lock);
        c.stopped = true;
        update(c);
    }
    notify(c, true);
}

void disconnect(Volume& v) {
    auto& c = v.channel;
    {
        LockedIrq guard(c.lock);
        __atomic_store_n(&c.dead, true, __ATOMIC_RELEASE);
        update(c);
    }
    notify(c, true);
    // Complete waiters without doing reclamation under the queue lock.
    // Copies in progress finish themselves when they drop the copy pin.
    unsigned __int128 key = 0;
    for (;;) {
        Call* dispose = nullptr;
        {
            LockedIrq guard(c.lock);
            if (c.first) {
                dispose = finish(c, *c.first, -TU_ENOTCONN);
            } else if (auto* entry = c.issued.lower_bound(key)) {
                key = entry->key + 1;
                auto& call = *static_cast<Call*>(entry->object);
                if (!call.copying)
                    dispose = finish(c, call, -TU_ENOTCONN);
            } else {
                break;
            }
        }
        publish(dispose);
    }
    abort_writes(v);
}

long exchange(Volume& v, user::Process& p, unsigned op, uintptr_t arg, size_t size) {
    auto& c = v.channel;
    if (op == TU_UF_MAP && size == sizeof(tunix_userfs_slot))
        return map(v, p, arg);
    if (op == TU_UF_QUERY && size == sizeof(tunix_userfs_stats)) {
        tunix_userfs_stats stats;
        {
            LockedIrq guard(c.lock);
            LockedIrq slots(c.slot_lock);
            stats = c.stats;
        }
        return user::copy_to(*p.space, arg, &stats, size) ? 0 : -TU_EFAULT;
    }
    if (op == TU_UF_STOP && !arg && !size) {
        disconnect(v);
        return 0;
    }
    if (op != TU_UF_RECEIVE && op != TU_UF_REPLY && !(op == TU_UF_UNMAP && !size))
        return -TU_EINVAL;
    Slot* slot;
    {
        LockedIrq guard(c.slot_lock);
        auto* node = c.slots.find(arg);
        if (!node)
            return -TU_EINVAL;
        slot = static_cast<Slot*>(node->object);
        if (slot->space != p.space || __atomic_exchange_n(&slot->busy, true, __ATOMIC_ACQUIRE))
            return -TU_EBUSY;
        if (op == TU_UF_UNMAP) {
            c.slots.remove(slot->index);
            --c.stats.slots;
        }
    }
    if (op == TU_UF_UNMAP) {
        // The index no longer admits users. Revoke the mapping and return
        // wired credits outside the lock, after the TLB acknowledgement.
        destroy(slot);
        return 0;
    }
    long result = op == TU_UF_RECEIVE ? receive(v, *slot, size) : reply(v, *slot, size);
    __atomic_store_n(&slot->busy, false, __ATOMIC_RELEASE);
    if (op == TU_UF_RECEIVE && result == -TU_ENODEV && !disconnected(v))
        disconnect(v);
    return result;
}

// Final endpoint release or provider image retirement, after all provider
// calls have quiesced. Do not release the frames before the TLB acknowledgments.
void destroy_slots(Volume& v) {
    auto& c = v.channel;
    while (auto* index = c.slots.lower_bound(0)) {
        auto* slot = static_cast<Slot*>(index->object);
        c.slots.remove(*index);
        destroy(slot);
    }
}
}

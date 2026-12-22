// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Linux v6.12 fs/notify/inotify/{inotify_user,inotify_fsnotify}.c is the
// reference for event padding, overflow signaling and tail coalescing.
#include "inotify_queue.hpp"
#include "fsnotify_internal.hpp"
#include <kernel/heap.hpp>
#include <kernel/tuning.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::vfs::inotify {
namespace {
// Slab granularity, independent of queue depth. Every possible record must
// fit in one chunk, including the NUL and the ABI's final padding.
constexpr unsigned allocation = 2048;
constexpr unsigned capacity = allocation - sizeof(Queue::Chunk);

constexpr unsigned padded_name(unsigned length) {
    return (length + sizeof(Header) - 1) & ~(sizeof(Header) - 1);
}

static_assert(sizeof(Queue::Chunk) + sizeof(Header) + padded_name(TU_NAME_MAX + 1) <= allocation);

bool same_name(const uint8_t* stored, const char* name, unsigned length) {
    for (unsigned i = 0; i < length; ++i)
        if (stored[i] != uint8_t(name[i]))
            return false;
    return true;
}

void free_chunk(Queue::Chunk* chunk) {
    chunk->~Chunk();
    memory::deallocate(chunk);
    tuning::notification_metric(tuning::inotify_queue_bytes, -int(allocation));
}
}

Queue::Queue() : limit(tuning::get(tuning::inotify_max_queued)) {
    emergency.end = sizeof(Header);
}

Queue::~Queue() {
    while (head) {
        auto* old = head;
        head = old->next;
        if (old != &emergency)
            free_chunk(old);
    }
    if (spare)
        free_chunk(spare);
}

Queue::Chunk* Queue::new_chunk() {
    if (spare) {
        auto* chunk = spare;
        spare = nullptr;
        return chunk;
    }
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               allocation) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(allocation, alignof(Chunk));
    if (!storage)
        return nullptr;
    auto* chunk = new (storage) Chunk(static_cast<uint8_t*>(storage) + sizeof(Chunk));
    charge.commit();
    chunk->charge = static_cast<task_resource::Ticket&&>(charge);
    tuning::notification_metric(tuning::inotify_queue_bytes, allocation);
    return chunk;
}

void Queue::append(Chunk& chunk) {
    if (tail)
        tail->next = &chunk;
    else
        head = &chunk;
    tail = &chunk;
}

void Queue::wake() {
    __atomic_add_fetch(&sequence, 1u, __ATOMIC_RELEASE);
    changed.wake_all();
}

void Queue::close() {
    wake();
    events.notify();
}

unsigned Queue::ready() const {
    return size() ? TU_POLLIN : 0;
}

void Queue::overflow() {
    if (overflowing)
        return;
    overflowing = true;
    append(emergency);
    tuning::notification_metric(tuning::inotify_overflows);
    publish(sizeof(Header));
}

void Queue::push(int wd, uint32_t mask, uint32_t cookie, const char* name) {
    if (records >= limit)
        return overflow();

    unsigned length = 0;
    if (name) {
        while (name[length])
            ++length;
        ++length;
    }
    const unsigned padding = padded_name(length);
    const unsigned span = sizeof(Header) + padding;
    if (tail && tail != &emergency && mask != TU_IN_IGNORED &&
        (tail != head || tail->last >= reserved_end)) {
        const auto prior = tail->at(tail->last);
        if (prior.wd == wd && prior.mask == mask && prior.cookie == cookie &&
            prior.len == padding &&
            same_name(tail->data + tail->last + sizeof(Header), name, length)) {
            tuning::notification_metric(tuning::inotify_coalesced);
            return;
        }
    }
    if (!tail || tail == &emergency || tail->end + span > capacity) {
        auto* chunk = new_chunk();
        if (!chunk)
            return overflow();
        append(*chunk);
    }
    const Header header{wd, mask, cookie, padding};
    auto* destination = tail->data + tail->end;
    __builtin_memcpy(destination, &header, sizeof(header));
    if (length) {
        __builtin_memcpy(destination + sizeof(header), name, length);
        __builtin_memset(destination + sizeof(header) + length, 0, padding - length);
    }
    tail->last = tail->end;
    tail->end += span;
    publish(span);
}

void Queue::publish(unsigned span) {
    ++records;
    // Writers own gate. Only readiness and FIONREAD sample bytes locklessly.
    const auto before = size();
    __atomic_store_n(&bytes, before + span, __ATOMIC_RELEASE);
    if (!before) {
        wake();
        events.notify();
    }
}

void Queue::consume(unsigned length, unsigned count) {
    records -= count;
    __atomic_store_n(&bytes, size() - length, __ATOMIC_RELEASE);
    head->begin += length;
    if (head->begin != head->end)
        return;
    auto* old = head;
    head = old->next;
    if (!head)
        tail = nullptr;
    old->next = nullptr;
    old->begin = 0;
    if (old == &emergency) {
        overflowing = false;
    } else if (!spare) {
        old->end = old->last = 0;
        spare = old;
    } else {
        free_chunk(old);
    }
}

long Queue::read(File& file, Transfer& transfer, size_t length) {
    struct Wait {
        Queue& queue;
        File& file;
        uint64_t observed;
    } wait{*this, file, 0};

    size_t done = 0;
    for (;;) {
        const uint8_t* source = nullptr;
        unsigned span = 0, count = 0;
        {
            fsnotify::Guard lock(gate);
            if (head && !reserved_end) {
                // One checked copy per run of whole records. No locks survive
                // a fault, which can itself require a filesystem operation.
                unsigned at = head->begin;
                while (at < head->end) {
                    const unsigned size = sizeof(Header) + head->at(at).len;
                    if (size > length - done - span)
                        break;
                    span += size;
                    at += size;
                    ++count;
                }
                if (!span)
                    return done ? long(done) : -TU_EINVAL;
                source = head->data + head->begin;
                reserved_end = at;
            } else {
                if (done)
                    return long(done);
                if (file.closing())
                    return -TU_EBADF;
                if (reserved_end)
                    contended = true;
                if (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK)
                    return -TU_EAGAIN;
                wait.observed = __atomic_load_n(&sequence, __ATOMIC_ACQUIRE);
            }
        }
        if (source) {
            const bool copied = transfer.out(transfer.context, done, source, span);
            fsnotify::Guard lock(gate);
            if (copied)
                consume(span, count);
            reserved_end = 0;
            if (contended && head) {
                // Another reader may have drained to EAGAIN while this
                // prefix was reserved. Re-arm edge-triggered observers too.
                wake();
                events.notify();
            }
            contended = false;
            if (!copied)
                return done ? long(done) : -TU_EFAULT;
            done += span;
            if (done == length || !head)
                return long(done);
            continue;
        }

        user::InterruptWait registration(changed);
        auto predicate = [](void* opaque) {
            auto& w = *static_cast<Wait*>(opaque);
            return w.file.closing() ||
                   __atomic_load_n(&w.queue.sequence, __ATOMIC_ACQUIRE) != w.observed;
        };
        if (changed.wait(predicate, &wait, UINT64_MAX, true) == thread::WaitResult::interrupted)
            return -TU_EINTR;
    }
}
}

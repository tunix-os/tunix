// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "funded.hpp"
#include "unix_lanes.hpp"
#include <kernel/debug.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/heap.hpp>
#include <kernel/memory.hpp>
#include <kernel/user_memory.hpp>
#include <new>

namespace kernel::ipc::direct {
bool Pages::prepare(uint32_t uid, unsigned pages) {
    // The frame vector is socket metadata. The pages themselves share
    // the VM's system and UID budgets with other wired IPC. Reserving the
    // frame bytes in the queue pool as well would starve mediated fallback.
    const size_t bytes = size_t(pages) * sizeof(*frames);
    if (!local_socket_accounting.charge(bytes))
        return false;
    payer = user::workload::current_controller();
    if (!user::workload::reserve_memory(payer, bytes + size_t(pages) * wire::page, funded::flags)) {
        local_socket_accounting.uncharge(bytes);
        payer = nullptr;
        return false;
    }
    owner = user::reserve_wired_pages(uid, pages);
    if (!owner && recover_window_pages(uid, pages))
        owner = user::reserve_wired_pages(uid, pages);
    if (owner)
        frames = static_cast<uint64_t*>(memory::allocate_zeroed(pages, sizeof(*frames)));
    count = pages;
    if (frames) {
        unsigned i = 0;
        for (; i < pages; ++i) {
            frames[i] = memory::allocate_frame();
            if (!frames[i])
                break;
            __builtin_memset(at(size_t(i) * wire::page), 0, wire::page);
        }
        if (i == pages)
            return true;
    }
    release();
    return false;
}

void Pages::release() {
    if (!count)
        return;
    if (frames) {
        for (unsigned i = 0; i < count && frames[i]; ++i)
            memory::release_frame(frames[i]);
        memory::deallocate(frames);
    }
    if (owner)
        user::release_wired_pages(*owner, count);
    user::workload::release_memory(payer, size_t(count) * (wire::page + sizeof(*frames)),
                                   funded::flags);
    local_socket_accounting.uncharge(size_t(count) * sizeof(*frames));
    *this = {};
}

uintptr_t Pages::map(user::Space& space, void* binding, bool writable) const {
    auto va = user::reserve_stream_pages(space, frames, count, binding);
    const unsigned rights = user::read | (writable ? unsigned(user::write) : 0u);
    if (va && !user::activate_service_mapping(space, va, binding, rights)) {
        if (!user::revoke_service_mapping(space, va, binding))
            debug::panic("direct", "lost unpublished mapping");
        return 0;
    }
    return va;
}

void* Pages::at(size_t offset) const {
    return reinterpret_cast<void*>(memory::direct_base + frames[offset / wire::page] +
                                   (offset % wire::page));
}

bool Slice::copy(vfs::Transfer& transfer, unsigned count) const {
    return wire::visit(position, count, capacity,
                       [&](unsigned index, size_t offset, unsigned done, unsigned bytes) {
                           const auto& data = extents[index];
                           if (offset + bytes > size_t(data.count) * wire::page)
                               return false;
                           while (bytes) {
                               const unsigned room = wire::page - offset % wire::page;
                               const auto n = bytes < room ? bytes : room;
                               if (!transfer.out(transfer.context, done, data.at(offset), n))
                                   return false;
                               done += n;
                               offset += n;
                               bytes -= n;
                           }
                           return true;
                       });
}

unsigned Lane::available() const {
    if (!capacity)
        return 0;
    const auto head = wire::load(receiver->position);
    const auto tail = sealed ? cut : wire::load(sender->position);
    const auto bytes = wire::distance(head, tail);
    return bytes <= capacity && bytes <= UINT32_MAX ? unsigned(bytes) : 0;
}

unsigned Lane::reserve(Slice& slice) {
    if (!available())
        return 0;
    const auto head = receiver->freeze();
    const auto tail = sealed ? cut : wire::load(sender->position);
    const auto bytes = wire::distance(head, tail);
    if (!bytes || bytes > capacity || bytes > UINT32_MAX) {
        receiver->thaw();
        return 0;
    }
    borrowed = true;
    slice = {payload, head & wire::mask, capacity};
    return unsigned(bytes);
}

void Lane::commit(const Slice& slice, unsigned count) {
    // Preserve a live userspace claim if its thread was interrupted during
    // copy. Its compare-exchange observes our new position and cannot double
    // consume. A zero count is a peek or a failed copy.
    // One bounded RMW preserves a racing cancel. Do not retry a CAS
    // against a peer-writable word while holding the queue lock.
    const auto delta = ((slice.position + count) & wire::mask) - slice.position;
    __atomic_fetch_add(&receiver->position, delta, __ATOMIC_RELEASE);
    borrowed = false;
    receiver->thaw();
}

void Lane::seal() {
    if (capacity && !sealed) {
        // The cut is kernel-private. Neither endpoint can move the position
        // of an accepted ancillary record by rewriting a shared cursor.
        __atomic_store_n(&source->sealed, 1u, __ATOMIC_RELEASE);
        cut = sender->freeze() & wire::mask;
        sealed = true;
    }
}

void Lane::resume() {
    if (capacity && !*used && !closed && !credentials && sealed) {
        sender->thaw();
        __atomic_store_n(&source->sealed, 0u, __ATOMIC_RELEASE);
        sealed = false;
    }
}

void Lane::shutdown() {
    seal();
    closed = true;
}

Pair* Pair::create(uint32_t uid, PollSource& events) {
    if (!local_socket_accounting.charge(sizeof(Pair)))
        return nullptr;
    auto* storage = ipc::funded::allocate(sizeof(Pair), alignof(Pair));
    if (!storage) {
        local_socket_accounting.uncharge(sizeof(Pair));
        return nullptr;
    }
    auto* pair = new (storage) Pair{};
    pair->uid = uid;
    pair->events = &events;
    if (!pair->notification.prepare(uid, 1)) {
        pair->destroy();
        return nullptr;
    }
    for (unsigned i = 0; i < 2; ++i) {
        auto& lane = pair->lanes[i];
        lane.source = &pair->signals().end[i];
        lane.destination = &pair->signals().end[1 - i];
        lane.source->sealed = 1;
    }
    return pair;
}

void Pair::destroy() {
    for (auto& lane : lanes)
        for (auto& data : lane.payload)
            data.release();
    for (auto& side : sides)
        side.progress.release();
    notification.release();
    this->~Pair();
    ipc::funded::deallocate(this);
    local_socket_accounting.uncharge(sizeof(Pair));
}

void Pair::kick(unsigned side) const {
    // Readers wait on our transmit lane. Writers wait on their own. Check
    // both regardless of what the client reports. The interest counters are
    // kernel-owned and armed before each final readiness check.
    const unsigned peer = 1 - side;
    // A live binding kicked its actual peer. Preserve the placement hint
    // through epoll without granting either side scheduling authority.
    constexpr auto placement = thread::WakePlacement::stream;
    const auto& interest = signals().end[peer];
    if (wire::load(interest.readers))
        lanes[side].readable->wake_all(placement);
    if (wire::load(interest.writers))
        lanes[peer].writable->wake_all(placement);
    if (wire::load(interest.poll_read) || wire::load(interest.poll_write))
        (peer && peer_events ? peer_events : events)->notify(placement);
}

void Pair::notify() const {
    for (const auto& lane : lanes) {
        lane.readable->wake_all();
        lane.writable->wake_all();
    }
    events->notify();
    if (peer_events)
        peer_events->notify();
}
} // namespace kernel::ipc::direct

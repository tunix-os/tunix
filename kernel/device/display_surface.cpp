// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/display_surface.hpp>
#include <kernel/debug.hpp>
#include <kernel/ipc.hpp>
#include <kernel/object_index.hpp>
#include <tunix/display_inventory.h>
#include <tunix/render_allocation.h>
#include <tunix/render_memory.h>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::device::display_surface {
struct Offer {
    ObjectNode id_node, receiver_node, range_node;
    Offer** windows{};
    uint64_t physical{};
    memory::Cache cache{};
    Offer* next{};
    Offer** link{};
    const uint64_t* frames{};
    uint64_t identity{}, receiver{}, image{}, offset{}, bytes{};
    user::Space* space{};
    uintptr_t address{};
    bool stream{}, released{};
};

namespace {
thread::Mutex gate;
ObjectIndex identities, receivers, window_ranges;
uint64_t issued;

struct Guard {
    Guard() {
        if (!gate.lock())
            debug::panic("display", "surface registry lock");
    }

    ~Guard() {
        gate.unlock();
    }
};

unsigned __int128 key(uint64_t incarnation, uint64_t identity) {
    return (static_cast<unsigned __int128>(incarnation) << 64) | identity;
}

// Invalidate both indices and replace every live CPU alias before relinquishing
// the grant-owned frame vector. The old VA remains inert through VM teardown.
void remove(Offer& o) {
    if (!identities.remove(o.id_node) || !receivers.remove(o.receiver_node))
        debug::panic("display", "lost surface membership");
    if (o.windows && !window_ranges.remove(o.range_node))
        debug::panic("display", "lost host-visible extent");
    *o.link = o.next;
    if (o.next)
        o.next->link = o.link;
    if (o.space) {
        // A GPU reset cannot wait for a dead client to unmap. Substitute
        // the VM's private discard frame, then wait for remote TLBs before
        // the grant owner can return this PCI range to the GPU.
        const bool closed = o.stream ? user::close_stream_mappings(*o.space, &o.address, 1, &o)
                                     : user::close_service_mapping(*o.space, o.address, &o);
        if (!closed)
            debug::panic("display", "lost live renderer mapping");
        user::release_space(*o.space);
    }
    o.~Offer();
    memory::deallocate(&o);
}

// Registry gate held. Publish the identity only after successful copyout.
long publish(Offer*& first, const tunix_service_peer& peer, vfs::Transfer& transfer,
             tunix_display_surface& r, const uint64_t* frames, uintptr_t driver_address,
             uint64_t physical = 0, memory::Cache cache = memory::Cache::write_back) {
    if (issued == UINT64_MAX)
        return -TU_EOVERFLOW;
    auto* storage = memory::allocate(sizeof(Offer), alignof(Offer));
    if (!storage)
        return -TU_ENOMEM;
    auto* o = new (storage) Offer{};
    o->identity = r.identity = ++issued;
    o->receiver = peer.incarnation;
    o->image = peer.image;
    o->offset = r.offset;
    o->bytes = r.bytes;
    o->frames = frames;
    o->physical = physical;
    o->cache = cache;
    o->stream = physical || r.operation == TU_RENDER_WINDOW_TRANSFER;
    if (physical)
        o->windows = &first;
    r.address = driver_address;
    if (!transfer.out(transfer.context, 0, &r, sizeof(r))) {
        o->~Offer();
        memory::deallocate(o);
        return -TU_EFAULT;
    }
    if (!identities.insert(o->id_node, o->identity, o) ||
        !receivers.insert(o->receiver_node, key(o->receiver, o->identity), o))
        debug::panic("display", "duplicate surface identity");
    if (physical && !window_ranges.insert(o->range_node, physical + o->bytes - 1, o))
        debug::panic("display", "overlapping device aperture");
    o->next = first;
    o->link = &first;
    if (first)
        first->link = &o->next;
    first = o;
    return 0;
}
}

long offer(Offer*& first, user::Process& driver, const uint64_t* frames, size_t count,
           size_t pixel_offset, vfs::Transfer& transfer, tunix_display_surface& r,
           size_t frame_offset, uintptr_t driver_address) {
    const auto first_page = (r.offset - frame_offset) / memory::page_size;
    const auto pages = r.bytes / memory::page_size;
    if (!frames || r.peer < 0 || r.identity || r.address || !r.bytes ||
        ((r.offset | r.bytes) & (memory::page_size - 1)) || r.offset < pixel_offset ||
        r.offset < frame_offset || first_page > count || pages > count - first_page)
        return -TU_EINVAL;
    if (user::active_service_role(driver) != service_image::Role::gpu_driver)
        return -TU_EPERM;
    tunix_service_peer peer{};
    if (auto error = ipc::service_peer(r.peer, peer))
        return error;
    const bool supervisor =
        peer.role == TU_ROLE_INIT && peer.flags == TUNIX_SERVICE_PEER_SUPERVISOR;
    const bool terminal =
        peer.role == TU_ROLE_TERMINAL && peer.flags == TUNIX_SERVICE_PEER_DELEGATED;
    const bool compositor = peer.role == TU_ROLE_NONE && peer.flags == TUNIX_SERVICE_PEER_DISPLAY;
    // Only a new allocation can reach a render client. Never alias an
    // existing scanout, another peer's data or the command/response prefix.
    const bool renderer = driver_address && !peer.role && peer.flags == TUNIX_SERVICE_PEER_RENDER;
    const bool eligible =
        r.operation == TU_RENDER_WINDOW_TRANSFER ? renderer : supervisor || terminal || compositor;
    if (!eligible || !peer.incarnation || !peer.image || peer.provider != driver.incarnation)
        return -TU_EPERM;
    {
        Guard lock;
        for (auto* o = first; o; o = o->next)
            if (r.offset < o->offset + o->bytes && o->offset < r.offset + r.bytes)
                return -TU_EBUSY;
    }
    // The caller holds the grant mutex. No other offer can claim these
    // pages while we erase the previous renderer's pixels. Other GPUs
    // can enroll concurrently with this bulk memory operation.
    for (size_t i = 0; !driver_address && i < pages; ++i) {
        auto* data = reinterpret_cast<void*>(memory::direct_base + frames[first_page + i]);
        __builtin_memset(data, 0, memory::page_size);
    }
    Guard lock;
    return publish(first, peer, transfer, r, frames + first_page, driver_address);
}

long window(Offer*& first, user::Process& driver, uint64_t base, uint64_t bytes,
            vfs::Transfer& transfer, tunix_display_surface& r) {
    if (r.address || user::active_service_role(driver) != service_image::Role::gpu_driver)
        return -TU_EPERM;
    if (r.operation == TU_RENDER_WINDOW_INFO) {
        if (r.peer != -1 || r.identity || r.offset || r.bytes)
            return -TU_EINVAL;
        r.bytes = bytes;
        return transfer.out(transfer.context, 0, &r, sizeof(r)) ? 0 : -TU_EFAULT;
    }
    if (r.operation == TU_RENDER_WINDOW_WITHDRAW) {
        if (r.peer != -1 || !r.identity || r.offset || r.bytes)
            return -TU_EINVAL;
        Guard lock;
        const auto* node = identities.find(r.identity);
        if (!node)
            return -TU_ENOENT; // Image retirement may have won.
        auto& o = *static_cast<Offer*>(node->object);
        if (o.windows != &first)
            return -TU_EPERM;
        remove(o);
        return 0;
    }

    memory::Cache cache;
    switch (r.operation) {
    case TU_RENDER_WINDOW_OFFER_WB:
        cache = memory::Cache::write_back;
        break;
    case TU_RENDER_WINDOW_OFFER_WC:
        cache = memory::Cache::write_combining;
        break;
    case TU_RENDER_WINDOW_OFFER_UC:
        cache = memory::Cache::uncached;
        break;
    default:
        return -TU_EINVAL;
    }
    if (r.peer < 0 || r.identity || !r.bytes || ((r.offset | r.bytes) & (memory::page_size - 1)) ||
        r.offset >= bytes || r.bytes > bytes - r.offset)
        return -TU_EINVAL;
    tunix_service_peer peer{};
    if (auto error = ipc::service_peer(r.peer, peer))
        return error;
    if (peer.role || peer.flags != TUNIX_SERVICE_PEER_RENDER || !peer.incarnation || !peer.image ||
        peer.provider != driver.incarnation)
        return -TU_EPERM;
    Guard lock;
    // The first occupied interval ending at or above our first byte is
    // the only possible overlap, since admitted intervals are disjoint.
    const auto start = base + r.offset;
    const auto* next = window_ranges.lower_bound(start);
    if (next && static_cast<Offer*>(next->object)->physical < start + r.bytes)
        return -TU_EBUSY;
    return publish(first, peer, transfer, r, nullptr, 0, start, cache);
}

long attach(user::Process& p, uintptr_t request) {
    tunix_display_surface r{};
    if (!user::copy_from(*p.space, &r, request, sizeof(r)))
        return -TU_EFAULT;
    if (r.version != 1 || r.size != sizeof(r) ||
        (r.operation != TU_DISPLAY_ATTACH && r.operation != TU_DISPLAY_DETACH) || r.peer != -1 ||
        !r.identity || r.offset || r.bytes || r.address)
        return -TU_EINVAL;
    Guard lock;
    auto* node = identities.find(r.identity);
    if (!node)
        return user::active_service_role(p) == service_image::Role::none ? -TU_EPERM : -TU_ENOENT;
    auto& o = *static_cast<Offer*>(node->object);
    // A render-only worker can accept pixel-transfer and coherent buffer
    // offers. Login and compositor surfaces remain outside that grant.
    if (o.receiver != p.incarnation || o.image != p.image_epoch ||
        (!o.stream && user::confinement::active(p)))
        return -TU_EPERM;
    if (r.operation == TU_DISPLAY_DETACH) {
        if (o.space != p.space || !o.address || o.released)
            return -TU_EINVAL;
        if (!user::revoke_service_mapping(*o.space, o.address, &o))
            debug::panic("display", "lost relinquished surface");
        user::release_space(*o.space);
        o.space = nullptr;
        o.address = 0;
        o.released = true;
        return 0;
    }
    if (o.released)
        return -TU_EPERM;
    if (o.space || __atomic_load_n(&p.space->process_owners, __ATOMIC_ACQUIRE) != 1)
        return -TU_EBUSY;
    if (o.stream && !user::prepare_stream_close(*p.space))
        return -TU_ENOMEM;
    if (o.windows)
        r.address = user::reserve_stream_window(*p.space, o.physical, o.bytes, o.cache, &o);
    else {
        const auto pages = o.bytes / memory::page_size;
        r.address = o.stream ? user::reserve_stream_pages(*p.space, o.frames, pages, &o)
                             : user::reserve_service_pages(*p.space, o.frames, pages, &o);
    }
    if (!r.address)
        return -TU_ENOMEM;
    r.bytes = o.bytes;
    long error = -TU_ENOMEM;
    if ((o.stream || user::prepare_service_mapping_close(*p.space, r.address, &o)) &&
        user::activate_service_mapping(*p.space, r.address, &o, user::read | user::write)) {
        if (user::copy_to(*p.space, request, &r, sizeof(r))) {
            o.space = p.space;
            user::retain_space(*o.space);
            o.address = r.address;
            return 0;
        }
        error = -TU_EFAULT;
    }
    if (!user::revoke_service_mapping(*p.space, r.address, &o))
        debug::panic("display", "surface attachment rollback");
    return error;
}

long withdraw(Offer*& first, uint64_t identity) {
    Guard lock;
    for (auto* o = first; o; o = o->next)
        if (o->identity == identity) {
            remove(*o);
            return 0;
        }
    return -TU_ENOENT;
}

void retire(Offer*& first) {
    Guard lock;
    while (first)
        remove(*first);
}

void retire_process(user::Process& p) {
    Guard lock;
    while (auto* node = receivers.lower_bound(key(p.incarnation, 0))) {
        auto& o = *static_cast<Offer*>(node->object);
        if (o.receiver != p.incarnation)
            break;
        remove(o);
    }
}
}

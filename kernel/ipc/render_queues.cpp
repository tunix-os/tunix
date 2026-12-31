// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "render_queues.hpp"
#include "funded.hpp"
#include "unix_lanes.hpp"
#include <kernel/debug.hpp>
#include <kernel/service_bindings.hpp>
#include "../proc/user_internal.hpp"
#include <tunix/render_queue.h>

namespace kernel::ipc::render_queues {
struct Binding;

/** Neither an array index nor a wakeup authorizes a GPU operation. The
 * kernel looks only at the first cache line of each pinned page vector.
 * The driver copies and admits every untrusted record in its own context. */
struct Pair {
    unsigned references{1}, capacity{};
    direct::Pages rings[2];
    Binding* ends[2]{};
    bool closed{};

    void stop();
    void put();

    tunix_render_cursor& cursor(unsigned side) const {
        return *static_cast<tunix_render_cursor*>(rings[side].at());
    }
};

struct Binding {
    ObjectNode identity, descriptor;
    vfs::Files* files;
    vfs::File* file;
    user::Space* space;
    Port* port;
    PollSource* peer;
    Pair* pair;
    unsigned side;
    direct::Pages header;
    uintptr_t bases[3]; // Local, peer, read-only view. Never take a VA from either ring.

    tunix_render_queue_view& view() const {
        return *static_cast<tunix_render_queue_view*>(header.at());
    }

    bool prepare(uint32_t uid, uint64_t id);
    void release(bool exposed);
};

void Pair::stop() {
    closed = true;
    for (auto* end : ends)
        if (end)
            __atomic_store_n(&end->view().state, TU_RENDER_QUEUE_CLOSED, __ATOMIC_RELEASE);
}

void Pair::put() {
    if (__atomic_sub_fetch(&references, 1u, __ATOMIC_ACQ_REL))
        return;
    for (auto& ring : rings)
        ring.release();
    this->~Pair();
    funded::deallocate(this);
}

void Port::revoke() {
    LockedIrq guard(lock);
    revoked = true;
    if (pair)
        pair->stop();
}

unsigned Port::ready(unsigned side) {
    LockedIrq guard(lock);
    if (!pair || !pair->ends[side])
        return 0;
    if (pair->closed)
        return TU_POLLPRI;
    if (!pair->ends[1 - side])
        return 0;
    const auto head = __atomic_load_n(&pair->cursor(side).consumed, __ATOMIC_ACQUIRE);
    const auto tail = __atomic_load_n(&pair->cursor(1 - side).published, __ATOMIC_ACQUIRE);
    return head != tail ? TU_POLLPRI : 0;
}

bool Binding::prepare(uint32_t uid, uint64_t id) {
    if (!user::prepare_stream_close(*space) || !header.prepare(uid, 1))
        return false;
    bases[0] = pair->rings[side].map(*space, this, true);
    bases[1] = pair->rings[1 - side].map(*space, this, false);
    view() = {TU_RENDER_QUEUE_CLOSED, pair->capacity, id, bases[0], bases[1]};
    bases[2] = header.map(*space, this, false);
    return bases[0] && bases[1] && bases[2];
}

void Binding::release(bool exposed) {
    // A partial copyout can already have exposed the addresses. As on fork,
    // every cached pointer must keep pointing to an inert region after close.
    if (exposed) {
        if (!user::close_stream_mappings(*space, bases, 3, this))
            debug::panic("render queue", "lost published mapping");
    } else {
        for (auto base : bases)
            if (base && !user::revoke_service_mapping(*space, base, this))
                debug::panic("render queue", "lost unpublished mapping");
    }
    header.release();
    pair->put();
    user::release_space(*space);
    vfs::put(file);
    vfs::release(files);
    this->~Binding();
    funded::deallocate(this);
}

namespace {
using Key = unsigned __int128;
// Identity issuance is cold and system-wide, so a forked child's first
// registration cannot accept an inherited kick. No global wake-path lock.
constinit SpinLock issuer;
uint64_t next_identity = 1;

Key key(uint64_t incarnation, uint64_t member) {
    return (Key{incarnation} << 64) | member;
}

// Round up to a power of two so the producer and consumer can wrap cheaply.
// A queue starts at one page per direction. Larger queues are limited by
// the wire index width and the same UID, workload and wired budgets as IPC.
long allocate_pair(uint32_t uid, uint32_t minimum, Pair*& out) {
    constexpr auto page = direct::wire::page;
    constexpr auto header = sizeof(tunix_render_cursor);
    unsigned capacity = 1;
    while (header + 2 * size_t(capacity) * sizeof(tunix_render_request) <= page)
        capacity *= 2;
    while (capacity < minimum) {
        if (capacity > UINT32_MAX / 2)
            return -TU_EOVERFLOW;
        capacity *= 2;
    }

    auto* storage = funded::allocate(sizeof(Pair), alignof(Pair));
    if (!storage)
        return -TU_ENOMEM;
    auto* pair = new (storage) Pair{};
    pair->capacity = capacity;
    const auto pages = [&](size_t stride) {
        return (header + stride * capacity + page - 1) / page;
    };
    if (!pair->rings[0].prepare(uid, pages(sizeof(tunix_render_request))) ||
        !pair->rings[1].prepare(uid, pages(sizeof(tunix_render_completion)))) {
        pair->put();
        return -TU_ENOMEM;
    }
    out = pair;
    return 0;
}

// The provider can only join the offer on its own accepted connection.
// Pin while mapping. Client withdrawal or revocation can still win before
// commit, in which case both views stay closed.
long acquire(Port& port, unsigned side, uint32_t uid, const tunix_service_binding& request,
             Pair*& pair) {
    {
        LockedIrq guard(port.lock);
        if (port.revoked)
            return -TU_EPIPE;
        if (!side) {
            if (request.identity)
                return -TU_EINVAL;
            if (port.pair)
                return -TU_EBUSY;
        } else {
            pair = port.pair;
            if (request.sequence || !pair || pair->closed || pair->ends[1] || !pair->ends[0] ||
                pair->ends[0]->view().identity != request.identity)
                return -TU_ESTALE;
            __atomic_add_fetch(&pair->references, 1u, __ATOMIC_RELAXED);
            return 0;
        }
    }
    return allocate_pair(uid, request.sequence, pair);
}

bool commit(Binding& b, user::Process& process, unsigned fd) {
    LockedIrq guard(b.port->lock);
    auto& pair = *b.pair;
    if (b.port->revoked || pair.closed || pair.ends[b.side] ||
        b.port->pair != (b.side ? &pair : nullptr))
        return false;
    {
        auto& files = *b.files;
        LockedIrq index(files.render_queue_lock);
        if (__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE))
            return false;
        if (!files.render_identities.insert(b.identity, key(process.incarnation, b.view().identity),
                                            &b) ||
            !files.render_descriptors.insert(b.descriptor, uint64_t(fd) + 1, &b))
            debug::panic("render queue", "duplicate binding");
        __atomic_add_fetch(&files.service_bindings, 1u, __ATOMIC_RELEASE);
    }
    b.port->pair = &pair;
    pair.ends[b.side] = &b;
    if (b.side) {
        for (auto* end : pair.ends)
            __atomic_store_n(&end->view().state, TU_RENDER_QUEUE_ACTIVE, __ATOMIC_RELEASE);
    } else
        __atomic_store_n(&b.view().state, TU_RENDER_QUEUE_OFFERED, __ATOMIC_RELEASE);
    return true;
}

long enroll(user::Process& process, const tunix_service_binding& request, uintptr_t address) {
    auto& files = *process.files;
    if (__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&process.space->process_owners, __ATOMIC_ACQUIRE) != 1 ||
        __atomic_load_n(&files.process_owners, __ATOMIC_ACQUIRE) != 1)
        return -TU_ENOTSUP;
    vfs::File* file;
    const auto fd = unsigned(request.descriptor);
    if (auto error = vfs::get(files, fd, TU_RIGHT_READ | TU_RIGHT_WRITE | TU_RIGHT_POLL, file))
        return error;
    unsigned side;
    PollSource* peer;
    auto* port = resolve(process, *file, side, peer);
    if (!port) {
        vfs::put(file);
        return -TU_ENOTSUP;
    }

    const auto uid = user::credentials(process).user.real;
    Pair* pair = nullptr;
    if (auto error = acquire(*port, side, uid, request, pair)) {
        vfs::put(file);
        return error;
    }
    uint64_t id;
    {
        LockedIrq guard(issuer);
        id = next_identity;
        if (id)
            ++next_identity;
    }
    void* storage = id ? funded::allocate(sizeof(Binding), alignof(Binding)) : nullptr;
    if (!storage) {
        pair->put();
        vfs::put(file);
        return id ? -TU_ENOMEM : -TU_EOVERFLOW;
    }
    auto* b = new (storage) Binding{};
    b->files = &files;
    b->file = file;
    b->space = process.space;
    b->pair = pair;
    b->port = port;
    b->side = side;
    b->peer = peer;
    vfs::retain(files);
    user::retain_space(*b->space);
    if (!b->prepare(uid, id)) {
        b->release(false);
        return -TU_ENOMEM;
    }
    auto result = request;
    result.identity = id;
    result.control = b->bases[2];
    result.sequence = pair->capacity;
    if (!user::copy_to(*b->space, address, &result, sizeof(result))) {
        b->release(true);
        return -TU_EFAULT;
    }
    if (!commit(*b, process, fd)) {
        b->release(true);
        return -TU_EPIPE;
    }
    return 0;
}

// A zero member denotes all of this image's bindings, or the entire
// descriptor table when retiring by FD. Never wait with an index locked.
Binding* take(vfs::Files& files, const user::Process* owner, uint64_t member) {
    LockedIrq guard(files.render_queue_lock);
    auto& index = owner ? files.render_identities : files.render_descriptors;
    const auto id = owner ? owner->incarnation : 0;
    auto* node = index.lower_bound(key(id, member));
    if (!node || (member ? node->key != key(id, member) : uint64_t(node->key >> 64) != id))
        return nullptr;
    auto* b = static_cast<Binding*>(node->object);
    if (!files.render_identities.remove(b->identity) ||
        !files.render_descriptors.remove(b->descriptor))
        debug::panic("render queue", "lost binding");
    return b;
}

bool withdraw(vfs::Files& files, const user::Process* owner, uint64_t member) {
    while (auto* b = take(files, owner, member)) {
        {
            LockedIrq guard(b->port->lock);
            auto& pair = *b->pair;
            pair.stop();
            pair.ends[b->side] = nullptr;
            if (!pair.ends[1 - b->side])
                b->port->pair = nullptr;
        }
        __atomic_sub_fetch(&b->files->service_bindings, 1u, __ATOMIC_RELEASE);
        b->peer->notify();
        b->file->operations->source(*b->file)->notify();
        b->release(true);
        if (member)
            return true;
    }
    return false;
}
}

long kick(user::Process& process, uint64_t id) {
    // Snapshot only the opposite source. The file pins the entire transport.
    // No user-provided cursor, slot or authority lookup on the wake path.
    PollSource* peer;
    vfs::File* file;
    {
        auto& files = *process.files;
        LockedIrq guard(files.render_queue_lock);
        auto* node = files.render_identities.find(key(process.incarnation, id));
        if (!node)
            return -TU_ENOENT;
        auto& b = *static_cast<Binding*>(node->object);
        if (__atomic_load_n(&b.view().state, __ATOMIC_ACQUIRE) != TU_RENDER_QUEUE_ACTIVE)
            return -TU_EPIPE;
        file = b.file;
        vfs::retain_file(*file);
        peer = b.peer;
    }
    peer->notify(thread::WakePlacement::ordinary, TU_POLLPRI);
    vfs::put(file);
    return 0;
}

long control(user::Process& process, unsigned operation, const tunix_service_binding& request,
             uintptr_t address) {
    if (operation == TU_BINDING_ENROLL) {
        if (request.descriptor < 0)
            return -TU_EINVAL;
        service_binding::FilesChange gate(*process.files);
        return enroll(process, request, address);
    }
    if (request.descriptor != -1 || !request.identity || request.sequence)
        return -TU_EINVAL;
    if (operation == TU_BINDING_KICK)
        return kick(process, request.identity);
    if (operation != TU_BINDING_RELEASE)
        return -TU_ENOTSUP;
    service_binding::FilesChange gate(*process.files);
    return withdraw(*process.files, &process, request.identity) ? 0 : -TU_ENOENT;
}

void retire(user::Process& process) {
    if (process.files)
        withdraw(*process.files, &process, 0);
}

void retire(vfs::Files& files, int descriptor) {
    if (__atomic_load_n(&files.service_bindings, __ATOMIC_ACQUIRE))
        withdraw(files, nullptr, descriptor < 0 ? 0 : uint64_t(descriptor) + 1);
}
}

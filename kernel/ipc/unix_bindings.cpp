// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "unix_lanes.hpp"
#include "local_socket_internal.hpp"
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <kernel/local_socket.hpp>
#include <kernel/user_memory.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc::direct {
// The binding is indexed twice, but owned by its connection. The indices
// protect only lookup and pins. In particular a page allocation, shootdown,
// or slow user copy on one connection cannot obstruct another connection.
struct Binding {
    ObjectNode identity_node, descriptor_node, expanded_node;
    Pair* pair{};
    vfs::Files* files{};
    vfs::File* file{};
    user::Space* space{};
    unsigned side{};
    uint64_t identity{};
    Pages header;
    uintptr_t control{};

    wire::View& view() const {
        return *static_cast<wire::View*>(header.at());
    }

    uintptr_t map(Pages& data, bool writable);
    void rollback(uintptr_t va);
    void release(bool exposed);
};

namespace {
using Key = unsigned __int128;
constinit ObjectIndex identities, descriptors, expanded;
constinit SpinLock index_lock;
uint64_t next_identity = 1;
uint64_t next_window = 1;

// Only larger-than-page directions participate. Index by the charged UID
// and age, so one user cannot walk or discard another user's working set.
// No list maintenance or timestamp sampling is needed on the data path.
// All membership changes, including rotation, hold index_lock.
void untrack(Binding& b) {
    if (b.expanded_node.object) {
        if (!expanded.remove(b.expanded_node))
            debug::panic("local-stream", "lost window");
        b.expanded_node.object = nullptr;
    }
}

void track(Binding& b) {
    untrack(b);
    if (next_window &&
        !expanded.insert(b.expanded_node, (Key{b.pair->uid} << 64) | next_window++, &b))
        debug::panic("local-stream", "duplicate window");
}

Key key(const void* owner, uint64_t member = 0) {
    return (Key{uintptr_t(owner)} << 64) | member;
}

struct Guard {
    thread::Mutex& lock;

    explicit Guard(thread::Mutex& mutex) : lock(mutex) {
        if (!lock.lock())
            debug::panic("local-stream", "lifecycle outside process context");
    }

    ~Guard() {
        lock.unlock();
    }
};

// A file pin transitively protects the socket, pair and wait sources. The
// binding itself may retire after lookup, so revalidate after a sleeping lock.
struct Pin {
    vfs::File* file{};
    Pair* link{};
    uint64_t identity{};
    unsigned side{};

    bool select(const ObjectIndex& index, const void* owner, uint64_t member = 0,
                bool require_active = false, bool require_poll = false) {
        LockedIrq guard(index_lock);
        auto* node = index.lower_bound(key(owner, member));
        if (!node || (member ? node->key != key(owner, member)
                             : uint64_t(node->key >> 64) != uintptr_t(owner)))
            return false;
        auto& binding = *static_cast<Binding*>(node->object);
        // A dormant socketpair can be reassigned at exec. Never arm a
        // wait on lanes that a later incarnation might activate.
        if (require_active && !wire::load(binding.view().active))
            return false;
        if (require_poll && !binding.view().can_poll)
            return false;
        hold(binding);
        return true;
    }

    void hold(Binding& b) {
        file = b.file;
        __atomic_add_fetch(&file->references, 1u, __ATOMIC_RELAXED);
        link = b.pair;
        identity = b.identity;
        side = b.side;
    }

    Binding* current() const {
        auto* b = link->sides[side].binding;
        return b && b->identity == identity ? b : nullptr;
    }

    ~Pin() {
        vfs::put(file);
    }
};

wire::Progress& progress(Pair& pair, unsigned index) {
    return *static_cast<wire::Progress*>(pair.sides[index].progress.at());
}

bool prepare_lanes(Pair& pair) {
    for (unsigned i = 0; i < 2; ++i) {
        auto& data = pair.lanes[i].payload[0];
        if (!data.frames && !data.prepare(pair.uid, 1))
            return false;
        auto& cursor = pair.sides[i].progress;
        if (!cursor.frames) {
            if (!cursor.prepare(pair.uid, 1))
                return false;
            progress(pair, i).produced.position = wire::valid | wire::stop;
            progress(pair, i).consumed.position = wire::valid;
        }
    }
    return true;
}

bool prepare(Binding& b) {
    auto& link = *b.pair;
    if (!prepare_lanes(link) || !user::prepare_stream_close(*b.space) ||
        !b.header.prepare(link.uid, 1))
        return false;

    auto& view = b.view();
    view.side = b.side;
    view.identity = b.identity;
    view.local = b.map(link.sides[b.side].progress, true);
    view.remote = b.map(link.sides[1 - b.side].progress, false);
    view.signals = b.map(link.notification, false);
    view.transmit.address[0] = b.map(link.lanes[b.side].payload[0], true);
    view.receive.address[0] = b.map(link.lanes[1 - b.side].payload[0], false);
    view.transmit.capacity = view.receive.capacity = wire::page;
    if (!view.local || !view.remote || !view.signals || !view.transmit.address[0] ||
        !view.receive.address[0])
        return false;
    b.control = b.map(b.header, false);
    return b.control;
}

void start(Pair& pair) {
    if (!pair.sides[0].binding || !pair.sides[1].binding)
        return;
    for (unsigned i = 0; i < 2; ++i) {
        auto& lane = pair.lanes[i];
        LockedIrq guard(*lane.lock);
        lane.sender = &progress(pair, i).produced;
        lane.receiver = &progress(pair, 1 - i).consumed;
        lane.capacity = wire::page;
        lane.resume(); // Pending mediated bytes always come first.
    }
    for (auto& side : pair.sides)
        __atomic_store_n(&side.binding->view().active, 1u, __ATOMIC_RELEASE);
}

// Add geometrically sized extents at an empty boundary. Never remap a live
// payload and never change the wrap mask underneath a claimed writer.
long expand(Binding& b, uint32_t demand) {
    auto& pair = *b.pair;
    auto& lane = pair.lanes[b.side];
    auto* peer = pair.sides[1 - b.side].binding;
    if (pair.retired || !peer || !demand)
        return -TU_ENOTSUP;
    auto& tx = b.view().transmit;
    auto& rx = peer->view().receive;
    const auto limit = wire::load(lane.source->limit);
    const auto target = demand < limit ? demand : limit;
    while (tx.capacity < target) {
        const unsigned i = 64u - __builtin_clzll(tx.capacity) - wire::page_shift;
        if (i >= wire::extents)
            return -TU_EOVERFLOW;
        auto& data = lane.payload[i];
        if (!data.prepare(pair.uid, unsigned(tx.capacity / wire::page)))
            return -TU_ENOMEM;
        const auto source = b.map(data, true);
        const auto destination = source ? peer->map(data, false) : 0;
        bool published = false;
        if (destination) {
            LockedIrq guard(*lane.lock);
            if (!lane.closed && !lane.sealed && !lane.borrowed) {
                const auto tail = lane.sender->freeze();
                const auto head = wire::load(lane.receiver->position);
                if (!((head | tail) & wire::busy) && !wire::distance(head, tail)) {
                    tx.address[i] = source;
                    rx.address[i] = destination;
                    lane.capacity *= 2;
                    __atomic_store_n(&rx.capacity, lane.capacity, __ATOMIC_RELEASE);
                    __atomic_store_n(&tx.capacity, lane.capacity, __ATOMIC_RELEASE);
                    published = true;
                }
                lane.sender->thaw();
            }
        }
        if (!published) {
            b.rollback(source);
            peer->rollback(destination);
            data.release();
            return destination ? -TU_EAGAIN : -TU_ENOMEM;
        }
        if (i == 1) {
            LockedIrq index(index_lock);
            track(b);
        }
    }
    return 0;
}

// Holding lifecycle serializes growth and retirement. Both cursors must
// also be quiescent. A kernel copy owns a separate trusted pin because
// either application could modify the busy bit on its own cursor.
unsigned trim(Binding& b) {
    auto& pair = *b.pair;
    auto* peer = pair.sides[1 - b.side].binding;
    if (pair.retired || !peer)
        return 0;
    auto& lane = pair.lanes[b.side];
    auto& tx = b.view().transmit;
    auto& rx = peer->view().receive;
    uint64_t before;
    {
        LockedIrq guard(*lane.lock);
        before = lane.capacity;
        if (before <= wire::page || lane.borrowed || lane.sealed || lane.closed || *lane.used)
            return 0;
        auto tail = lane.sender->freeze();
        auto head = lane.receiver->freeze();
        bool empty = !((head | tail) & wire::busy) && !wire::distance(head, tail);
        if (empty) {
            // Keep the base window live. No claimant of the smaller mask
            // can address any extent about to be withdrawn.
            lane.capacity = wire::page;
            __atomic_store_n(&rx.capacity, lane.capacity, __ATOMIC_RELEASE);
            __atomic_store_n(&tx.capacity, lane.capacity, __ATOMIC_RELEASE);
        }
        lane.receiver->thaw();
        lane.sender->thaw();
        if (!empty)
            return 0;
    }

    {
        LockedIrq index(index_lock);
        untrack(b);
    }
    const unsigned count = __builtin_ctzll(before) - wire::page_shift;
    // Neither the stream lock nor the index lock spans a shootdown. Even
    // discarded extents leave inert VAs, just like a closed connection.
    if (!user::close_stream_mappings(*b.space, tx.address + 1, count, &b) ||
        !user::close_stream_mappings(*peer->space, rx.address + 1, count, peer))
        debug::panic("local-stream", "lost window mapping");
    for (unsigned i = 1; i <= count; ++i) {
        __atomic_store_n(&tx.address[i], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&rx.address[i], 0, __ATOMIC_RELEASE);
        lane.payload[i].release();
    }
    return unsigned(before / wire::page - 1);
}

// Both sides permanently fall back to the mediated stream on withdrawal.
// An fd inherited through fork/SCM_RIGHTS can still drain already sent bytes.
// No later endpoint can acquire the old peer's cursors or shared data.
void stop(Binding& b) {
    auto& link = *b.pair;
    {
        LockedIrq guard(index_lock);
        for (auto& side : link.sides)
            if (side.binding)
                untrack(*side.binding);
        if (!identities.remove(b.identity_node) || !descriptors.remove(b.descriptor_node))
            debug::panic("local-stream", "binding not indexed");
    }
    // Only a never-activated anonymous offer can be picked up by a new
    // image. It cannot contain accepted direct bytes. Retire every old
    // alias before discarding staging, including peer-controlled cursors.
    const bool dormant = link.peer_events && !link.retired && !link.sides[1 - b.side].binding;
    __atomic_store_n(&b.view().open, 0u, __ATOMIC_RELEASE);
    if (dormant) {
        link.sides[b.side].binding = nullptr;
        link.sides[b.side].owner = {};
        __atomic_sub_fetch(&b.files->service_bindings, 1u, __ATOMIC_RELEASE);
        b.release(true);
        for (unsigned i = 0; i < 2; ++i) {
            link.sides[i].progress.release();
            link.lanes[i].payload[0].release();
        }
        return;
    }
    link.retired = true;
    for (auto& side : link.sides)
        if (side.binding)
            __atomic_store_n(&side.binding->view().active, 0u, __ATOMIC_RELEASE);
    for (auto& lane : link.lanes) {
        LockedIrq guard(*lane.lock);
        lane.shutdown();
    }
    link.sides[b.side].binding = nullptr;
    __atomic_sub_fetch(&b.files->service_bindings, 1u, __ATOMIC_RELEASE);
    link.notify();
    b.release(true);
}

long publish(user::Process& process, unsigned fd, uintptr_t output, const Binding& b) {
    tunix_service_binding out{1,
                              sizeof(tunix_service_binding),
                              TU_INTERFACE_UNIX,
                              0,
                              int32_t(fd),
                              0,
                              b.identity,
                              b.control,
                              0,
                              0};
    return user::copy_to(*process.space, output, &out, sizeof(out)) ? 0 : -TU_EFAULT;
}

long enroll(user::Process& process, unsigned fd, uintptr_t output) {
    auto& files = *process.files;
    Guard enrollment(files.enrollment_gate);
    Pin pin;
    if (auto error = vfs::get(files, fd, TU_RIGHT_READ | TU_RIGHT_WRITE, pin.file))
        return error;
    if (__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&files.process_owners, __ATOMIC_ACQUIRE) != 1 ||
        __atomic_load_n(&process.space->process_owners, __ATOMIC_ACQUIRE) != 1)
        return -TU_ENOTSUP;
    const bool standalone = anonymous(*pin.file);
    if (standalone) {
        pin.link = pair(*pin.file, pin.side);
        if (!pin.link) {
            // Fork/exec launchers commonly hold a duplicate until the
            // child is ready. A temporary refusal must be retryable.
            if (__atomic_load_n(&pin.file->slots, __ATOMIC_ACQUIRE) != 1)
                return -TU_EAGAIN;
            pin.link = offer(*pin.file, pin.side);
            if (!pin.link)
                return -TU_ENOTSUP;
        }
    } else {
        if (!local_socket::matches(*pin.file))
            return -TU_ENOTSUP;
        auto& socket = *static_cast<local_socket::Socket*>(pin.file->context);
        LockedIrq guard(socket.lock);
        if (!socket.lane || !(pin.link = pair(*socket.lane, pin.side)))
            return -TU_ENOTSUP;
    }
    auto& link = *pin.link;
    Guard guard(link.lifecycle);
    auto& side = link.sides[pin.side];
    if (link.retired)
        return -TU_ENOTSUP;
    if (standalone && !side.binding) {
        // slots counts installed FDs and admitted transfers across every
        // table. Poll, checked I/O and temporary kernel pins do not count.
        if (__atomic_load_n(&pin.file->slots, __ATOMIC_ACQUIRE) != 1)
            return -TU_EAGAIN;
    } else if (side.owner.process != process.incarnation ||
               side.owner.image != process.image_epoch) {
        return -TU_ENOTSUP;
    }
    // Descriptor zero needs an exact lookup too. Store fd+1 in the index.
    const auto description = key(&files, uint64_t(fd) + 1);
    if (side.binding)
        return side.binding->descriptor_node.key == description
                   ? publish(process, fd, output, *side.binding)
                   : -TU_ENOTSUP;

    uint64_t id;
    {
        LockedIrq index(index_lock);
        if (!next_identity)
            return -TU_EOVERFLOW;
        id = next_identity++;
    }
    if (!local_socket_accounting.charge(sizeof(Binding)))
        return -TU_ENOMEM;
    auto* storage = memory::allocate(sizeof(Binding), alignof(Binding));
    if (!storage) {
        local_socket_accounting.uncharge(sizeof(Binding));
        return -TU_ENOMEM;
    }
    auto* b = new (storage) Binding{};
    b->file = pin.file;
    __atomic_add_fetch(&b->file->references, 1u, __ATOMIC_RELAXED);
    b->files = &files;
    vfs::retain(files);
    b->space = process.space;
    user::retain_space(*b->space);
    b->pair = &link;
    b->side = pin.side;
    b->identity = id;
    if (!prepare(*b)) {
        b->release(false);
        return -TU_ENOMEM;
    }
    uint64_t rights = 0;
    vfs::rights_get(files, fd, rights);
    b->view().can_transfer = (rights & TU_RIGHT_TRANSFER) != 0;
    b->view().can_poll = (rights & TU_RIGHT_POLL) != 0;
    publish_flags(*pin.file);
    // Copyout can fault after publishing a partial pointer. Keep stale VAs
    // inert on that path too. Nobody can transfer until open and active.
    if (auto error = publish(process, fd, output, *b)) {
        b->release(true);
        return error;
    }
    if (standalone)
        side.owner = {process.incarnation, process.image_epoch};
    side.binding = b;
    __atomic_add_fetch(&files.service_bindings, 1u, __ATOMIC_RELEASE);
    {
        LockedIrq index(index_lock);
        if (!identities.insert(b->identity_node, key(&process, id), b) ||
            !descriptors.insert(b->descriptor_node, description, b))
            debug::panic("local-stream", "duplicate binding");
    }
    __atomic_store_n(&b->view().open, 1u, __ATOMIC_RELEASE);
    start(link);
    return 0;
}

void withdraw(const ObjectIndex& index, const void* owner, uint64_t member) {
    for (;;) {
        Pin pin;
        if (!pin.select(index, owner, member))
            return;
        Guard guard(pin.link->lifecycle);
        if (auto* b = pin.current())
            stop(*b);
        if (member)
            return;
    }
}
} // namespace

bool recover_window_pages(uint32_t uid, unsigned pages) {
    // Bound slow-path work to one candidate per requested page and at
    // most one pass. Rotate even busy candidates to avoid repeatedly
    // probing the same sender. A miss simply preserves mediated I/O.
    uint64_t cutoff = 0;
    unsigned released = 0;
    for (unsigned attempt = 0; attempt < pages && released < pages; ++attempt) {
        Pin pin;
        {
            LockedIrq index(index_lock);
            if (!attempt)
                cutoff = next_window;
            auto* node = expanded.lower_bound(Key{uid} << 64);
            if (!node || (node->key >> 64) != uid || uint64_t(node->key) >= cutoff)
                break;
            auto& b = *static_cast<Binding*>(node->object);
            pin.hold(b);
            track(b);
        }
        // The caller may already hold its own pair lock during expansion.
        // Never nest a blocking acquisition of another pair.
        if (!pin.link->lifecycle.try_lock())
            continue;
        if (auto* current = pin.current())
            released += trim(*current);
        pin.link->lifecycle.unlock();
    }
    return released != 0;
}

uintptr_t Binding::map(Pages& data, bool writable) {
    auto va = user::reserve_stream_pages(*space, data.frames, data.count, this);
    if (va && !user::activate_service_mapping(
                  *space, va, this, user::read | (writable ? unsigned(user::write) : 0u))) {
        rollback(va);
        return 0;
    }
    return va;
}

void Binding::rollback(uintptr_t va) {
    if (va && !user::revoke_service_mapping(*space, va, this))
        debug::panic("local-stream", "lost unpublished mapping");
}

void Binding::release(bool exposed) {
    if (header.frames) {
        const auto& v = view();
        uintptr_t bases[4 + 2 * wire::extents];
        size_t count = 0;
        const auto collect = [&](uintptr_t va) {
            if (va)
                bases[count++] = va;
        };
        collect(control);
        collect(v.local);
        collect(v.remote);
        collect(v.signals);
        for (auto va : v.transmit.address)
            collect(va);
        for (auto va : v.receive.address)
            collect(va);
        if (exposed) {
            if (!user::close_stream_mappings(*space, bases, count, this))
                debug::panic("local-stream", "lost published mapping");
        } else {
            for (size_t i = 0; i < count; ++i)
                rollback(bases[i]);
        }
        header.release();
    }
    vfs::put(file);
    vfs::release(files);
    user::release_space(*space);
    this->~Binding();
    memory::deallocate(this);
    local_socket_accounting.uncharge(sizeof(Binding));
}

// A blocked direct reader needs only a notification. Its file pin keeps
// the queue, lane and signal counters alive. Never hold the lifecycle gate
// or a cursor claim while asleep. A sealed lane requires a mediated read
// (descriptor, EOF, competing reader or revoked authority).
static long wait_readable(Pin& pin, bool poll) {
    auto& lane = pin.link->lanes[1 - pin.side];
    if (poll) {
        // Only activated endpoints can reach here. Their progress pages
        // live through the file pin, including after withdrawal. The
        // ordinary interest/recheck below closes all races with the writer.
        auto& tx = progress(*pin.link, 1 - pin.side).produced;
        const auto tail = wire::load(tx.position);
        const auto head = wire::load(progress(*pin.link, pin.side).consumed.position);
        if ((tail & (wire::valid | wire::stop)) == wire::valid && !wire::distance(head, tail))
            thread::handoff(tx.position, tail);
    }
    Interest armed(&lane.destination->readers);
    user::InterruptWait registration(*lane.readable);

    struct Check {
        Lane& lane;
        bool poll;
    } check{lane, poll};

    const auto result = lane.readable->wait(
        [](void* pointer) {
            auto& [lane, poll] = *static_cast<Check*>(pointer);
            LockedIrq guard(*lane.lock);
            return !lane.capacity || lane.sealed || lane.borrowed ||
                   (!poll && wire::load(lane.destination->nonblocking)) || lane.available();
        },
        &check, UINT64_MAX, true);
    if (result == thread::WaitResult::interrupted)
        return -TU_EINTR;
    return result == thread::WaitResult::ready ? 0 : -TU_EINVAL;
}

long control(user::Process& process, unsigned op, const tunix_service_binding& request,
             uintptr_t output) {
    if (op == TU_BINDING_ENROLL)
        return request.descriptor < 0 || request.identity || request.sequence
                   ? -TU_EINVAL
                   : enroll(process, unsigned(request.descriptor), output);
    if (request.descriptor != -1 || !request.identity ||
        (op != TU_BINDING_TRANSMIT_WINDOW && request.sequence))
        return -TU_EINVAL;
    Pin pin;
    const bool poll = op == TU_BINDING_POLL_READ;
    const bool wait = poll || op == TU_BINDING_WAIT;
    if (!pin.select(identities, &process, request.identity, wait, poll))
        return -TU_ENOENT;
    if (wait)
        return wait_readable(pin, poll);
    if (op == TU_BINDING_KICK) {
        pin.link->kick(pin.side);
        return 0;
    }
    Guard guard(pin.link->lifecycle);
    auto* b = pin.current();
    if (!b)
        return -TU_ENOENT;
    if (op == TU_BINDING_TRANSMIT_WINDOW)
        return expand(*b, request.sequence);
    if (op != TU_BINDING_RELEASE)
        return -TU_ENOTSUP;
    stop(*b);
    return 0;
}

void retire(user::Process& process) {
    withdraw(identities, &process, 0);
}

void retire(vfs::Files& files, int descriptor) {
    if (__atomic_load_n(&files.service_bindings, __ATOMIC_ACQUIRE))
        withdraw(descriptors, &files, descriptor < 0 ? 0 : uint64_t(descriptor) + 1);
}

void publish_flags(vfs::File& file) {
    if (anonymous(file)) {
        unsigned side;
        if (auto* link = pair(file, side)) {
            LockedIrq guard(*link->lanes[side].lock);
            const auto flags = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE);
            __atomic_store_n(&link->signals().end[side].nonblocking,
                             unsigned(bool(flags & TU_O_NONBLOCK)), __ATOMIC_RELEASE);
        }
        return;
    }
    auto& socket = *static_cast<local_socket::Socket*>(file.context);
    // Changes through any descriptor must reach the mapping owner. Reload
    // after locking so concurrent F_SETFL calls cannot republish old flags.
    LockedIrq guard(socket.lock);
    if (socket.direct && socket.lane) {
        unsigned side;
        if (auto* link = pair(*socket.lane, side)) {
            auto flags = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE);
            __atomic_store_n(&link->signals().end[side].nonblocking,
                             unsigned(bool(flags & TU_O_NONBLOCK)), __ATOMIC_RELEASE);
        }
    }
}

void inspect(vfs::File& file, tunix_unix_stream_info& info) {
    unsigned side;
    auto* link = pair(file, side);
    if (!link)
        return;
    Guard guard(link->lifecycle);
    info.eligible = !link->retired;
    if (!link->sides[side].progress.frames)
        return;
    const auto& p = progress(*link, side);
    info.active = !link->retired && link->sides[0].binding && link->sides[1].binding;
    info.send_calls = wire::load(p.produced.calls);
    info.receive_calls = wire::load(p.consumed.calls);
    info.sent = wire::load(p.produced.bytes);
    info.received = wire::load(p.consumed.bytes);
    info.kicks = wire::load(p.produced.kicks) + wire::load(p.consumed.kicks);
    info.send_window = link->lanes[side].capacity;
    info.receive_window = link->lanes[1 - side].capacity;
}
} // namespace kernel::ipc::direct

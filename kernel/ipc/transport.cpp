// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "funded.hpp"
#include "render_queues.hpp"
#include "unix_lanes.hpp"
#include "socket_graph.hpp"
#include <kernel/user_iovecs.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/ipc.hpp>
#include <kernel/device_runtime.hpp>
#include <kernel/interactive_profile.hpp>
#include <kernel/cap_profile.hpp>
#include <kernel/heap.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/tuning.hpp>
#include <kernel/usb/seat.hpp>
#include "../proc/user_internal.hpp"
#include <tunix/render_allocation.h>
#include <tunix/render_provider.h>
#include <tunix/socket_pair.h>
#include <tunix/socket_options.h>
#include <new>

namespace kernel::ipc {
struct TransportLease {
    TransportLease* next{};
    TransportLease** link{};
};

namespace {
SpinLock lease_lock;
TransportLease *scanout_connections, *login_connections;

TransportLease*& connections(SeatBinding binding) {
    return binding == SeatBinding::active_login ? login_connections : scanout_connections;
}

bool current_epoch(SeatBinding binding, uint64_t grant) {
    return binding == SeatBinding::active_login ? usb::seat::current_desktop_epoch(grant)
                                                : usb::seat::current_display_grant(grant);
}

// lease_lock serializes both indices. Only the fast no-leases check on
// process exit reads an image list head without holding that lock.
void link_lease(TransportLease*& head, TransportLease& lease) {
    lease.next = head;
    lease.link = &head;
    if (lease.next)
        lease.next->link = &lease.next;
    __atomic_store_n(&head, &lease, __ATOMIC_RELEASE);
}

void unlink_lease(TransportLease& lease) {
    if (!lease.link)
        return;
    __atomic_store_n(lease.link, lease.next, __ATOMIC_RELEASE);
    if (lease.next)
        lease.next->link = lease.link;
    lease.link = nullptr;
}

constexpr unsigned copy_chunk = 4096;
constexpr unsigned record_header_bytes = sizeof(uint32_t);
SocketMemoryBudget copied_transport_accounting;

struct PeerChunk {
    user::workload::Controller* payer;
    PeerChunk* next;
    unsigned end;
    uint8_t bytes[memory::page_size - sizeof(payer) - sizeof(next) - sizeof(end)];

    unsigned written() const {
        return __atomic_load_n(&end, __ATOMIC_RELAXED);
    }

    void publish(unsigned bytes) {
        __atomic_store_n(&end, bytes, __ATOMIC_RELAXED);
    }
};

static_assert(sizeof(PeerChunk) == memory::page_size);
constexpr unsigned chunk_bytes = sizeof(PeerChunk::bytes);

void free_chunks(SocketMemoryBudget& budget, PeerChunk* chunk) {
    while (chunk) {
        auto* next = chunk->next;
        user::workload::release_memory(chunk->payer, sizeof(PeerChunk), funded::flags);
        memory::release_frame(reinterpret_cast<uintptr_t>(chunk) - memory::direct_base);
        budget.uncharge(sizeof(PeerChunk));
        chunk = next;
    }
}

struct PeerSpare {
    SocketMemoryBudget* budget;
    PeerChunk* first = nullptr;
    unsigned count = 0;

    ~PeerSpare() {
        if (first)
            free_chunks(*budget, first);
    }

    long prepare(unsigned needed) {
        while (count < needed) {
            if (!budget->charge(sizeof(PeerChunk)))
                return -TU_ENOBUFS;
            auto* payer = user::workload::current_controller();
            if (!user::workload::reserve_memory(payer, sizeof(PeerChunk), funded::flags)) {
                budget->uncharge(sizeof(PeerChunk));
                return -TU_ENOBUFS;
            }
            const auto frame = memory::allocate_frame();
            if (!frame) {
                user::workload::release_memory(payer, sizeof(PeerChunk), funded::flags);
                budget->uncharge(sizeof(PeerChunk));
                return -TU_ENOMEM;
            }
            auto* chunk = new (reinterpret_cast<void*>(memory::direct_base + frame)) PeerChunk;
            chunk->payer = payer;
            chunk->next = first;
            first = chunk;
            ++count;
        }
        return 0;
    }

    PeerChunk* take() {
        auto* chunk = first;
        first = chunk->next;
        --count;
        chunk->next = nullptr;
        return chunk;
    }
};

struct PeerCursor {
    PeerChunk* chunk = nullptr;
    unsigned offset = 0;
    PeerChunk* previous = nullptr;

    // The caller owns the requested prefix. Only follow links within that
    // prefix, because a writer may extend the last chunk or link a successor.
    unsigned available() const {
        return chunk->written() - offset;
    }

    void next() {
        previous = chunk;
        chunk = chunk->next;
        offset = 0;
    }

    void advance(unsigned bytes) {
        auto room = available();
        while (bytes > room) {
            bytes -= room;
            next();
            room = available();
        }
        offset += bytes;
    }
};

struct Payload {
    PeerCursor cursor;
    unsigned count = 0;
    direct::Slice prefix{};
    tunix_ucred sender{}; ///< Only queued kernel payloads can carry a sender.

    bool copy(vfs::Transfer& transfer) const {
        if (prefix.extents)
            return prefix.copy(transfer, count);
        auto at = cursor;
        for (unsigned done = 0; done < count;) {
            const auto room = at.available();
            const auto bytes = count - done < room ? count - done : room;
            if (bytes && !transfer.out(transfer.context, done, at.chunk->bytes + at.offset, bytes))
                return false;
            done += bytes;
            if (done < count)
                at.next();
        }
        return true;
    }
};

/** Private until a complete checked record can be published. Large sends copy
 * directly into the pages they queue, outside the IRQ-masked queue lock. */
struct PreparedRecord {
    SocketMemoryBudget& budget;
    PeerChunk *first = nullptr, *last = nullptr;

    ~PreparedRecord() {
        free_chunks(budget, first);
    }

    long stage(vfs::Transfer& transfer, uint32_t bytes) {
        PeerSpare spare{&budget};
        const auto total = bytes + record_header_bytes;
        const auto pages = (total + chunk_bytes - 1) / chunk_bytes;
        if (auto error = spare.prepare(pages))
            return error;
        for (unsigned done = 0; done < bytes;) {
            auto* chunk = spare.take();
            const unsigned header = first ? 0 : record_header_bytes;
            if (last)
                last->next = chunk;
            else {
                first = chunk;
                x86::copy_ram(chunk->bytes, &bytes, header);
            }
            last = chunk;
            const auto space = chunk_bytes - header;
            const auto count = bytes - done < space ? bytes - done : space;
            if (!transfer.in(transfer.context, done, chunk->bytes + header, count))
                return -TU_EFAULT;
            chunk->publish(header + count);
            done += count;
        }
        return 0;
    }
};

using Delivery = long (*)(vfs::Transfer&, const Payload&, SocketRights*, bool);

constexpr unsigned pipe_page = memory::page_size;
constexpr unsigned pipe_default_slots = 16;
static_assert(copy_chunk == pipe_page);

uint8_t* frame_bytes(uint64_t frame) {
    return reinterpret_cast<uint8_t*>(memory::direct_base + frame);
}

struct RetiredFrames {
    user::workload::Controller* payer = nullptr;
    uint64_t first = 0;

    void add(uint64_t frame) {
        *reinterpret_cast<uint64_t*>(frame_bytes(frame)) = first;
        first = frame;
    }

    ~RetiredFrames() {
        while (first) {
            const auto frame = first;
            first = *reinterpret_cast<const uint64_t*>(frame_bytes(frame));
            user::workload::release_memory(payer, pipe_page, funded::flags);
            memory::release_frame(frame);
        }
    }
};

struct PreparedFrames {
    user::workload::Controller* payer = nullptr;
    // A PIPE_BUF chunk intersects at most two pages.
    uint64_t frames[2]{};
    unsigned count = 0;

    ~PreparedFrames() {
        while (count) {
            memory::release_frame(frames[--count]);
            user::workload::release_memory(payer, pipe_page, funded::flags);
        }
    }

    bool ensure(unsigned required) {
        while (count < required) {
            if (!user::workload::reserve_memory(payer, pipe_page, funded::flags))
                return false;
            const auto frame = memory::allocate_frame();
            if (!frame) {
                user::workload::release_memory(payer, pipe_page, funded::flags);
                return false;
            }
            frames[count++] = frame;
        }
        return true;
    }
};

struct PipeBacking {
    user::workload::Controller* payer = nullptr;
    thread::Mutex resize_gate;
    user::UserAccount* owner = nullptr;
    uint64_t* frames = nullptr;
    unsigned slots = pipe_default_slots;
    uint64_t cached_frame = 0;

    // Resize keeps the original payer, even when requested by a peer.
    // A live frame array always holds a reference to that controller.
    uint64_t* prepare_index(unsigned count) const {
        const size_t bytes = count * sizeof(uint64_t);
        auto* index =
            static_cast<uint64_t*>(ipc::funded::allocate_for(payer, bytes, alignof(uint64_t)));
        if (index)
            __builtin_memset(index, 0, bytes);
        return index;
    }

    long initialize(uint32_t uid, bool privileged) {
        payer = user::workload::current_controller();
        if (const auto error = user::reserve_pipe_pages(uid, privileged, slots, owner))
            return error;
        frames = prepare_index(slots);
        if (!frames) {
            user::release_pipe_pages(*owner, slots);
            owner = nullptr;
            return -TU_ENOMEM;
        }
        return 0;
    }

    void release() {
        for (unsigned i = 0; i < slots; ++i) {
            if (frames[i]) {
                memory::release_frame(frames[i]);
                user::workload::release_memory(payer, pipe_page, funded::flags);
            }
        }
        if (cached_frame) {
            memory::release_frame(cached_frame);
            user::workload::release_memory(payer, pipe_page, funded::flags);
        }
        ipc::funded::deallocate(frames);
        user::release_pipe_pages(*owner, slots);
    }

    unsigned capacity() const {
        return slots * pipe_page;
    }

    unsigned admit(unsigned position, unsigned bytes, PreparedFrames& spare) {
        spare.payer = payer;
        const auto first = position / pipe_page;
        const auto end = first + ((position % pipe_page + bytes + pipe_page - 1) / pipe_page);
        unsigned missing = 0;
        for (auto index = first; index < end; ++index)
            missing += !frames[index % slots];
        if (cached_frame && missing)
            --missing;
        if (missing > spare.count)
            return missing;
        for (auto index = first; index < end; ++index) {
            auto& frame = frames[index % slots];
            if (frame)
                continue;
            if (cached_frame) {
                frame = cached_frame;
                cached_frame = 0;
            } else
                frame = spare.frames[--spare.count];
        }
        return 0;
    }

    void append(unsigned position, const uint8_t* source, unsigned bytes) {
        while (bytes) {
            const auto offset = position % pipe_page;
            const auto count = bytes < pipe_page - offset ? bytes : pipe_page - offset;
            auto* target = frame_bytes(frames[(position / pipe_page) % slots]) + offset;
            x86::copy_ram(target, source, count);
            bytes -= count;
            position += count;
            source += count;
        }
    }

    bool copy(unsigned head, unsigned bytes, vfs::Transfer& transfer) const {
        for (unsigned done = 0; done < bytes;) {
            const auto position = head + done;
            const auto offset = position % pipe_page;
            const auto count =
                bytes - done < pipe_page - offset ? bytes - done : pipe_page - offset;
            const auto* source = frame_bytes(frames[(position / pipe_page) % slots]) + offset;
            if (!transfer.out(transfer.context, done, source, count))
                return false;
            done += count;
        }
        return true;
    }

    void consume(unsigned head, unsigned count, bool drained, RetiredFrames& retired) {
        retired.payer = payer;
        const auto first = head / pipe_page;
        const auto end = (head + count + (drained ? pipe_page - 1 : 0)) / pipe_page;
        for (auto index = first; index < end; ++index) {
            auto& frame = frames[index % slots];
            if (!cached_frame)
                cached_frame = frame;
            else
                retired.add(frame);
            frame = 0;
        }
    }
};

struct Queue {
    SpinLock lock;
    thread::WaitQueue reader_available, readable, writable;
    bool reader_busy = false, resizing = false;
    bool reader_contended = false; // Set under lock by a failed wait predicate.
    unsigned head = 0, used = 0;
    bool reader_closed = false, writer_closed = false;
    bool passcred = false;
    // Credentials are run-length encoded. Keep the current run after a
    // partial read, independently of one-shot attached descriptor rights.
    tunix_ucred first_sender{}, last_sender{};
    SocketMemoryBudget* accounting = nullptr;
    PeerChunk *first = nullptr, *last = nullptr;
    unsigned first_offset = 0, peer_limit = 0;

    PipeBacking* pipe = nullptr;
    direct::Lane* lane = nullptr;

    bool has_bytes() const {
        return used || (lane && lane->available());
    }

    void stop_direct() {
        if (lane)
            lane->shutdown();
    }

    SocketRights* control_head = nullptr;
    SocketRights** control_tail = &control_head;

    unsigned capacity() const {
        return pipe ? pipe->capacity() : peer_limit;
    }

    unsigned room() const {
        const size_t occupied =
            size_t(used) + (pipe ? head % pipe_page : 0) + (lane ? lane->available() : 0);
        return resizing || occupied >= capacity() ? 0 : unsigned(capacity() - occupied);
    }

    void consume_pipe(unsigned count, RetiredFrames& retired) {
        used -= count;
        pipe->consume(head, count, !used, retired);
        head = used ? (head + count) % capacity() : 0;
    }

    /// Detach the consumed prefix in constant time using the reader's cursor.
    PeerChunk* consume_peer(unsigned count, PeerCursor at) {
        used -= count;
        head += count;
        if (!at.available() && at.chunk != last)
            at.next();
        auto* released = first;
        first = at.chunk;
        first_offset = used ? at.offset : 0;
        if (!used)
            last->publish(0); // Keep one warm chunk in a drained direction.
        if (!at.previous)
            return nullptr;
        at.previous->next = nullptr;
        return released;
    }

    unsigned distance(unsigned position) const {
        return position - head;
    }

    void append_control(SocketRights*& control) {
        control->position = head + used;
        *control_tail = control;
        control_tail = &control->next;
        control = nullptr;
    }

    SocketRights* take_control(unsigned bytes) {
        auto* first = control_head;
        auto** end = &first;
        while (*end && distance((*end)->position) < bytes) {
            first_sender = (*end)->sender;
            end = &(*end)->next;
        }
        control_head = *end;
        if (!control_head)
            control_tail = &control_head;
        *end = nullptr;
        return first;
    }

    PeerCursor cursor() const {
        return {first, first_offset};
    }

    uint32_t packet_length() const {
        auto at = cursor();
        uint32_t length;
        auto* out = reinterpret_cast<uint8_t*>(&length);
        for (unsigned done = 0; done != sizeof(length);) {
            const auto room = at.available();
            const auto bytes = sizeof(length) - done < room ? sizeof(length) - done : room;
            x86::copy_ram(out + done, at.chunk->bytes + at.offset, bytes);
            done += bytes;
            if (done != sizeof(length))
                at.next();
        }
        return length;
    }

    unsigned chunks_needed(unsigned count) const {
        const auto available = last ? chunk_bytes - last->written() : 0;
        return count > available ? (count - available + chunk_bytes - 1) / chunk_bytes : 0;
    }

    /// Publish prepared pages without copying or moving any live queue bytes.
    PeerChunk* append_record(PreparedRecord& record, unsigned count) {
        auto* idle = used ? nullptr : first;
        if (used)
            last->next = record.first;
        else {
            first = record.first;
            first_offset = 0;
        }
        last = record.last;
        record.first = nullptr;
        used += count;
        return idle;
    }

    void append(const void* source, unsigned count, PeerSpare& spare) {
        const auto* input = static_cast<const uint8_t*>(source);
        used += count;
        while (count) {
            if (!last || last->written() == chunk_bytes) {
                auto* next = spare.take();
                next->publish(0);
                if (last)
                    last->next = next;
                else
                    first = next;
                last = next;
            }
            const auto end = last->written();
            const auto space = chunk_bytes - end;
            const auto bytes = count < space ? count : space;
            x86::copy_ram(last->bytes + end, input, bytes);
            last->publish(end + bytes);
            input += bytes;
            count -= bytes;
        }
    }
};
struct Transport;

enum class ClientBinding : uint8_t { none, process_image, profile, live };

struct Endpoint {
    Transport* transport;
    Queue* input;
    Queue* output;
    tunix_ucred peer{};
    tunix_service_peer service_peer{};
    uint64_t display_grant = 0;
    tunix_login_peer login_peer{};
    uint64_t bound_process = 0, bound_image = 0;
    TransportLease image_lease{}, seat_lease{};
    unsigned reply_bytes{};
#if TUNIX_KEY_LATENCY_PROFILE
    bool trace_seat = false;
#endif
    ClientBinding binding = ClientBinding::none;
    vfs::File* pending_next = nullptr;
    socket_graph::Vertex incoming{};
};

struct Transport {
    unsigned references = 2;
    uint32_t uid = 0, gid = 0;
    TransportKind kind = TransportKind::channel;
    bool socket_pair = false; // Created by socketpair, never a service connection.
    PollSource events;
    SocketMemoryBudget* accounting = nullptr;
    size_t allocation = 0;

    Endpoint endpoints[2];
};

struct Pipe : Transport {
    Queue queue;
    PipeBacking backing;
};

struct Duplex : Transport {
    Queue queues[2];
    direct::Pair* direct_pair{};
    PollSource peer_events;
};

// Only packet transports can be render endpoints. Allocate ring backing
// only after enrollment. The authenticated service role is independent of
// the response size used to determine writability.
struct PacketPair : Duplex {
    render_queues::Port submissions;
};

render_queues::Port* render_port(Transport& transport) {
    if (transport.kind != TransportKind::packet ||
        transport.endpoints[0].binding != ClientBinding::live ||
        transport.endpoints[1].service_peer.flags != TUNIX_SERVICE_PEER_RENDER)
        return nullptr;
    return &static_cast<PacketPair&>(transport).submissions;
}

// The pair exists independently of enrollment. A persistent event watcher
// can therefore subscribe before either process makes its first libc call.
// No shared pages or lane metadata are required for an idle socketpair.
struct StreamPair : Duplex {
    thread::Mutex setup;
    uint32_t creator_uid{};
    bool offered = true;
};

bool stream_pair(const Transport& transport) {
    return transport.socket_pair && transport.kind == TransportKind::stream;
}

struct NamedPipe : Transport {
    Queue queue;
    PipeBacking backing;
    Endpoint ends[3]; // read, write and read/write descriptions
    thread::WaitQueue connected;
    unsigned readers = 0, writers = 0;
    uint64_t read_opens = 0, write_opens = 0;
};

bool byte_stream(const Transport& transport) {
    return transport.kind == TransportKind::pipe || transport.kind == TransportKind::stream;
}

// A pipe has one source. A connected byte stream also uses one underlying
// source for both socket relays and the shared lane's lifecycle events.
bool split_events(const Transport& transport) {
    return !byte_stream(transport) || stream_pair(transport);
}

bool socket(const Transport& transport) {
    return transport.kind == TransportKind::stream || transport.kind == TransportKind::packet ||
           transport.kind == TransportKind::datagram;
}

bool nonblocking(vfs::File& file, unsigned flags = 0) {
    return (flags & TU_MSG_DONTWAIT) ||
           __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK;
}

void notify(Transport& transport) {
    transport.events.notify();
    if (split_events(transport))
        static_cast<Duplex&>(transport).peer_events.notify();
}

// For a packet pair, only the opposite endpoint gains readable data or
// writable credit. Waking a request dispatcher because a client consumed
// its reply can schedule a second, entirely empty dispatch per exchange.
void notify_peer(Endpoint& actor, unsigned transition) {
    auto& transport = *actor.transport;
    if (byte_stream(transport))
        return notify(transport);
    auto& peer = &actor == &transport.endpoints[0] ? static_cast<Duplex&>(transport).peer_events
                                                   : transport.events;
    peer.notify(thread::WakePlacement::ordinary, transition);
}

void changed(Transport& transport, Queue& queue) {
    queue.readable.wake_all();
    queue.writable.wake_all();
    notify(transport);
}

void discard_closed(Queue& queue) {
    SocketRights* control;
    PeerChunk* chunks;
    RetiredFrames retired;
    {
        LockedIrq guard(queue.lock);
        if (!queue.reader_closed || queue.reader_busy || queue.resizing)
            return;
        control = queue.control_head;
        queue.control_head = nullptr;
        queue.control_tail = &queue.control_head;
        chunks = queue.first;
        queue.first = queue.last = nullptr;
        queue.first_offset = 0;
        if (queue.pipe && queue.used)
            queue.consume_pipe(queue.used, retired);
        queue.used = 0;
    }
    if (chunks)
        free_chunks(*queue.accounting, chunks);
    release_socket_rights(control);
}

void close_endpoint(Endpoint& endpoint) {
    auto& transport = *endpoint.transport;
    if (auto* port = render_port(transport))
        port->revoke();
    // Publish peer EOF before its write error. A poller can observe each queue
    // independently, including while discarded descriptor references retire.
    if (endpoint.output) {
        LockedIrq guard(endpoint.output->lock);
        endpoint.output->stop_direct();
        endpoint.output->writer_closed = true;
    }
    if (endpoint.input) {
        {
            LockedIrq guard(endpoint.input->lock);
            endpoint.input->stop_direct();
            endpoint.input->reader_closed = true;
        }
        discard_closed(*endpoint.input);
        changed(transport, *endpoint.input);
    }
    if (endpoint.output) {
        changed(transport, *endpoint.output);
    }
}

void put_transport(Transport& transport) {
    if (!__atomic_sub_fetch(&transport.references, 1u, __ATOMIC_ACQ_REL)) {
        if (transport.accounting)
            transport.accounting->uncharge(transport.allocation);
        if (transport.kind == TransportKind::pipe)
            static_cast<Pipe&>(transport).backing.release();
        else if (transport.kind == TransportKind::stream) {
            if (auto* link = static_cast<Duplex&>(transport).direct_pair)
                link->destroy();
        }
        ipc::funded::deallocate(&transport);
    }
}

void release_endpoint(Endpoint& endpoint) {
    if (endpoint.binding == ClientBinding::live) {
        LockedIrq guard(lease_lock);
        unlink_lease(endpoint.image_lease);
        unlink_lease(endpoint.seat_lease);
    }
    close_endpoint(endpoint);
    put_transport(*endpoint.transport);
}

void release(vfs::File& file) {
    release_endpoint(*static_cast<Endpoint*>(file.context));
}

bool image_owner(const Endpoint& endpoint) {
    if (endpoint.binding == ClientBinding::none)
        return true;
    auto* task = user::current_task();
    if (!task || !task->process)
        return false;
    auto& p = *task->process;
    auto* grant = p.space->cap_generation;
    return p.incarnation == endpoint.bound_process && p.image_epoch == endpoint.bound_image &&
           (endpoint.binding != ClientBinding::profile ||
            (grant && grant->admits(user::credentials(p).user.effective)));
}

// Hold the head across a faultable transfer, never across a wait for
// data. Most streams have one reader. In that case avoid registering and
// unregistering a wait queue under the process-wide signal lock on each
// pass through the read loop (including the pass after a wakeup).
long acquire_reader(Queue& queue, vfs::File& file, unsigned flags) {
    const auto claim = [](void* pointer) {
        auto& q = *static_cast<Queue*>(pointer);
        LockedIrq guard(q.lock);
        if (q.reader_busy || q.resizing) {
            q.reader_contended = true;
            return false;
        }
        q.reader_busy = true;
        return true;
    };
    if (thread::interruption_pending())
        return -TU_EINTR;
    if (claim(&queue))
        return 0;
    if (nonblocking(file, flags))
        return -TU_EAGAIN;
    // Recheck after registering. A previous owner may already have left.
    user::InterruptWait registration(queue.reader_available);
    const auto result = queue.reader_available.wait(claim, &queue, UINT64_MAX, true);
    return result == thread::WaitResult::ready ? 0 : -TU_EINTR;
}

void release_reader(Queue& queue) {
    bool wake, closed;
    {
        LockedIrq guard(queue.lock);
        queue.reader_busy = false;
        wake = queue.reader_contended;
        queue.reader_contended = false;
        closed = queue.reader_closed;
    }
    // Every contender that sleeps sets the bit again before parking. Wake
    // all so an interrupted contender cannot strand a reader or pipe resize.
    if (wake)
        queue.reader_available.wake_all();
    if (closed)
        discard_closed(queue);
}

long read_data(vfs::File& file, vfs::Transfer& transfer, size_t bytes, unsigned flags,
               Delivery delivery = nullptr) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    if (!image_owner(endpoint))
        return -TU_EPERM;
    auto& transport = *endpoint.transport;
    auto& queue = *endpoint.input; // Open access mode rejects the write endpoint.
    for (;;) {
        if (long error = acquire_reader(queue, file, flags))
            return error;
        unsigned count = 0, consumed = 0, start = 0;
        SocketRights* attached = nullptr;
        Payload payload;
        PeerCursor origin;
        bool eof, short_buffer = false;
        {
            LockedIrq guard(queue.lock);
            // The direct prefix is always before the first mediated record.
            // Short reads here keep SCM_RIGHTS attached to its original byte.
            const unsigned pending = bytes && queue.lane && !queue.reader_closed
                                         ? queue.lane->reserve(payload.prefix)
                                         : 0;
            eof = queue.reader_closed || (!pending && !queue.used && queue.writer_closed &&
                                          transport.kind != TransportKind::datagram);
            if (pending) {
                payload.count = count = consumed = unsigned(bytes < pending ? bytes : pending);
            } else if (queue.used && !queue.reader_closed) {
                start = queue.head;
                origin = queue.cursor();
                if (byte_stream(transport)) {
                    count = unsigned(bytes < queue.used ? bytes : queue.used);
                    // Atomicity bounds writes. The reader owns this queued
                    // prefix until checked copyout completes.
                    // The first attached byte delivers its control. End this
                    // recvmsg before the next control so both retain their
                    // position in the byte stream. Plain read drops control.
                    auto* control = queue.control_head;
                    if (delivery && control && queue.distance(control->position) < count) {
                        if (queue.passcred && control->position != queue.head) {
                            count = queue.distance(control->position);
                        } else {
                            attached = control;
                            if (control->next) {
                                const auto next = queue.distance(control->next->position);
                                if (next < count)
                                    count = next;
                            }
                        }
                    }
                    consumed = count;
                    if (!queue.pipe)
                        payload = {origin, count};
                } else {
                    const uint32_t length = queue.packet_length();
                    short_buffer = bytes < length && transport.kind == TransportKind::channel;
                    if (!short_buffer) {
                        count = unsigned(bytes < length ? bytes : length);
                        consumed = sizeof(length) + length;
                        if (queue.control_head && queue.control_head->position == queue.head)
                            attached = queue.control_head;
                        payload = {origin, count};
                        payload.cursor.advance(sizeof(length));
                    }
                }
                if (delivery && queue.passcred)
                    payload.sender = attached ? attached->sender : queue.first_sender;
            }
        }
        if (consumed) {
            // Reader serialization reserves the head across faultable copyout;
            // writers may append, but cannot overwrite unconsumed bytes.
            long delivered;
            if (queue.pipe)
                delivered = queue.pipe->copy(start, count, transfer) ? 0 : -TU_EFAULT;
            else {
                const bool truncated =
                    !byte_stream(transport) && consumed - sizeof(uint32_t) > count;
                delivered = delivery ? delivery(transfer, payload, attached, truncated)
                            : payload.copy(transfer) ? 0
                                                     : -TU_EFAULT;
            }
            const bool copied = delivered >= 0;
            SocketRights* retired = nullptr;
            RetiredFrames retired_frames;
            PeerChunk* retired_chunks = nullptr;
            if (payload.prefix.extents) {
                LockedIrq guard(queue.lock);
                queue.lane->commit(payload.prefix, copied && !(flags & TU_MSG_PEEK) ? count : 0);
            } else if (copied && !(flags & TU_MSG_PEEK)) {
                if (!queue.pipe)
                    origin.advance(consumed);
                LockedIrq guard(queue.lock);
                if (queue.control_head)
                    retired = queue.take_control(consumed);
                if (queue.pipe)
                    queue.consume_pipe(consumed, retired_frames);
                else
                    retired_chunks = queue.consume_peer(consumed, origin);
                if (queue.lane)
                    queue.lane->resume();
            }
            release_reader(queue);
            if (copied && !(flags & TU_MSG_PEEK)) {
                if (retired_chunks)
                    free_chunks(*queue.accounting, retired_chunks);
                release_socket_rights(retired);
                // Consuming bytes makes room for writers. Reader admission was
                // released above; sleepers waiting for data need no wake here.
                queue.writable.wake_all();
                notify_peer(endpoint, TU_POLLOUT);
            }
            if (!copied)
                return delivered;
#if TUNIX_KEY_LATENCY_PROFILE
            if (endpoint.trace_seat)
                thread::interactive::event(1, thread::interactive::seat_recv);
#endif
            return (flags & TU_MSG_TRUNC) && !byte_stream(transport)
                       ? long(consumed - sizeof(uint32_t))
                       : long(count);
        }
        release_reader(queue);
        if (short_buffer)
            return -TU_EMSGSIZE;
        if (eof)
            return 0;
        if (nonblocking(file, flags))
            return -TU_EAGAIN;

        // An anonymous stream may acquire its first lane between arming
        // and sleep. Re-arm against the new signals before parking again.
        struct ReadWait {
            Endpoint& endpoint;
            direct::Lane* observed;
        } wait{endpoint, __atomic_load_n(&queue.lane, __ATOMIC_ACQUIRE)};

        direct::Interest armed(wait.observed ? &wait.observed->destination->readers : nullptr);
        user::InterruptWait registration(queue.readable);
        const auto result = queue.readable.wait(
            [](void* pointer) {
                auto& [endpoint, observed] = *static_cast<ReadWait*>(pointer);
                auto& queue = *endpoint.input;
                LockedIrq guard(queue.lock);
                return observed != queue.lane || queue.has_bytes() || queue.reader_closed ||
                       (queue.writer_closed && endpoint.transport->kind != TransportKind::datagram);
            },
            &wait, UINT64_MAX, true);
        if (result == thread::WaitResult::interrupted)
            return -TU_EINTR;
        if (result != thread::WaitResult::ready)
            return -TU_EINVAL;
    }
}

long write_closed_error(TransportKind kind, bool output_closed, unsigned flags) {
    if (kind != TransportKind::datagram && !(flags & TU_MSG_NOSIGNAL)) {
        auto& task = *user::current_task();
        user::signal_send(task.process->pid, TU_SIGPIPE, task.tid);
    }
    return kind == TransportKind::datagram && !output_closed ? -TU_ECONNREFUSED : -TU_EPIPE;
}

long wait_writable(Queue& queue, unsigned needed, unsigned record_overhead = 0) {
    struct Query {
        Queue& queue;
        unsigned needed, overhead;
        direct::Lane* observed;
    } query{queue, needed, record_overhead, __atomic_load_n(&queue.lane, __ATOMIC_ACQUIRE)};

    direct::Interest armed(query.observed ? &query.observed->source->writers : nullptr);
    user::InterruptWait registration(queue.writable);
    const auto result = queue.writable.wait(
        [](void* pointer) {
            auto& [queue, needed, overhead, observed] = *static_cast<Query*>(pointer);
            LockedIrq guard(queue.lock);
            return observed != queue.lane || queue.reader_closed || queue.writer_closed ||
                   queue.room() >= needed ||
                   (overhead && needed - record_header_bytes > queue.capacity() - overhead);
        },
        &query, UINT64_MAX, true);
    if (result == thread::WaitResult::ready)
        return 0;
    return result == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EINVAL;
}

int allocate_control(unsigned descriptors, SocketRights*& result) {
    static_assert(alignof(SocketRights) >= alignof(vfs::Descriptor));
    const auto allocation = sizeof(SocketRights) + descriptors * sizeof(vfs::Descriptor);
    if (!local_socket_accounting.charge(allocation))
        return -TU_ENOBUFS;
    auto* storage = ipc::funded::allocate(allocation, alignof(SocketRights));
    if (!storage) {
        local_socket_accounting.uncharge(allocation);
        return -TU_ENOMEM;
    }
    result = new (storage) SocketRights{.capacity = descriptors};
    return 0;
}

// Stamp a syscall once, even when admitted in chunks. No allocation for the
// first writer, for a run of the same identity, or for an existing SCM_RIGHTS
// record. Recheck under the queue lock after every allocation or wait.
struct OutgoingControl {
    SocketRights** submitted;
    SocketRights* spare{};
    tunix_ucred identity{};

    ~OutgoingControl() {
        release_socket_rights(spare);
    }

    int prepare() {
        if (!identity.pid) {
            auto& process = *user::current_task()->process;
            const auto credentials = user::credentials(process);
            identity = {int32_t(process.pid), credentials.user.real, credentials.group.real};
            return 0;
        }
        return allocate_control(0, spare);
    }

    bool attach(Queue& queue) {
        const bool rights = submitted && *submitted;
        if (!queue.passcred && !queue.last_sender.pid && !rights)
            return true;
        if (queue.passcred && !identity.pid)
            return false;
        const auto sender = queue.passcred ? identity : tunix_ucred{};
        const auto& last = queue.last_sender;
        const bool change = queue.used && (sender.pid != last.pid || sender.uid != last.uid ||
                                           sender.gid != last.gid);
        if (rights || change) {
            auto& record = rights ? *submitted : spare;
            if (!record)
                return false;
            record->sender = sender;
            queue.append_control(record);
        }
        if (!queue.used)
            queue.first_sender = sender;
        queue.last_sender = sender;
        return true;
    }
};

long write_large_record(vfs::File& file, Endpoint& endpoint, vfs::Transfer& transfer, size_t bytes,
                        unsigned flags, SocketRights** control) {
    auto& transport = *endpoint.transport;
    auto& queue = *endpoint.output;
    const unsigned overhead = transport.kind == TransportKind::channel ? record_header_bytes : 32;
    PreparedRecord record{*queue.accounting};
    OutgoingControl ancillary{control};
    for (;;) {
        PeerChunk* idle = nullptr;
        bool accepted = false, room = false, output_closed, broken;
        {
            LockedIrq guard(queue.lock);
            output_closed = queue.writer_closed;
            broken = output_closed || queue.reader_closed;
            if (!broken) {
                if (bytes > queue.capacity() - overhead)
                    return -TU_EMSGSIZE;
                room = queue.room() >= bytes + record_header_bytes;
                if (room && record.first && ancillary.attach(queue)) {
                    idle = queue.append_record(record, unsigned(bytes) + record_header_bytes);
                    accepted = true;
                }
            }
        }
        if (accepted) {
            free_chunks(*queue.accounting, idle);
            queue.readable.wake_all();
            notify_peer(endpoint, TU_POLLIN);
            return long(bytes);
        }
        if (broken)
            return write_closed_error(transport.kind, output_closed, flags);
        if (!room) {
            if (nonblocking(file, flags))
                return -TU_EAGAIN;
            if (auto error = wait_writable(queue, unsigned(bytes) + record_header_bytes, overhead))
                return error;
        } else if (record.first) {
            if (auto error = ancillary.prepare())
                return error;
        } else if (auto error = record.stage(transfer, uint32_t(bytes))) {
            return error;
        }
    }
}

long write_data(vfs::File& file, vfs::Transfer& transfer, size_t bytes, unsigned flags,
                SocketRights** control = nullptr) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    if (!image_owner(endpoint))
        return -TU_EPERM;
    auto& transport = *endpoint.transport;
    auto& queue = *endpoint.output;
    if (!byte_stream(transport) && bytes > copy_chunk)
        return write_large_record(file, endpoint, transfer, bytes, flags, control);
    if (!bytes && transport.kind != TransportKind::packet &&
        transport.kind != TransportKind::datagram)
        return 0;
    uint8_t staging[copy_chunk];
    PreparedFrames frames;
    PeerSpare spare{queue.accounting};
    OutgoingControl ancillary{control};
    size_t done = 0;
    bool first = true;
    while (first || done < bytes) {
        first = false;
        const unsigned count = unsigned(bytes - done < copy_chunk ? bytes - done : copy_chunk);
        if (count && !transfer.in(transfer.context, done, staging, count))
            return done ? long(done) : -TU_EFAULT;
        unsigned sent = 0;
        bool accepted = false;
        for (;;) {
            bool broken, write_closed, need_control = false;
            unsigned needed_chunks = 0, needed_frames = 0;
            {
                LockedIrq guard(queue.lock);
                write_closed = queue.writer_closed;
                broken = queue.reader_closed || write_closed;
                if (!broken) {
                    if (queue.lane)
                        queue.lane->seal();
                    const auto room = queue.room();
                    const bool record = !byte_stream(transport);
                    const unsigned header = record ? sizeof(uint32_t) : 0;
                    if (record ? room >= count + header
                               : room >= count || ((!queue.pipe || bytes > copy_chunk) && room))
                        sent = room < count ? room : count;
                    if (sent || (record && !count && room >= header)) {
                        if (queue.pipe) {
                            const auto tail = queue.head + queue.used;
                            needed_frames = queue.pipe->admit(tail, sent, frames);
                            if (needed_frames)
                                sent = 0;
                            else {
                                queue.pipe->append(tail, staging, sent);
                                queue.used += sent;
                            }
                        } else {
                            const auto need = queue.chunks_needed(sent + header);
                            if (need > spare.count) {
                                needed_chunks = need;
                                sent = 0;
                            } else if (!ancillary.attach(queue)) {
                                need_control = true;
                                sent = 0;
                            } else {
                                if (record)
                                    queue.append(&count, header, spare);
                                queue.append(staging, sent, spare);
                                accepted = true;
                            }
                        }
                    }
                    if (queue.lane)
                        queue.lane->resume(); // Failed admission leaves no barrier behind.
                }
            }
            if (broken) {
                const auto error = write_closed_error(transport.kind, write_closed, flags);
                return done ? long(done) : error;
            }
            if (sent || accepted)
                break;
            if (need_control) {
                if (auto error = ancillary.prepare())
                    return done ? long(done) : error;
                continue;
            }
            if (needed_chunks) {
                if (auto error = spare.prepare(needed_chunks))
                    return done ? long(done) : error;
                continue;
            }
            if (needed_frames) {
                if (!frames.ensure(needed_frames))
                    return done ? long(done) : -TU_ENOMEM;
                continue;
            }
            if (nonblocking(file, flags))
                return done ? long(done) : -TU_EAGAIN;

            const auto needed = byte_stream(transport) && (!queue.pipe || bytes > copy_chunk)
                                    ? 1u
                                    : count + (byte_stream(transport) ? 0u : record_header_bytes);
            if (auto error = wait_writable(queue, needed))
                return done ? long(done) : error;
        }
        done += sent;
        queue.readable.wake_all();
        notify_peer(endpoint, TU_POLLIN);
        if (thread::interruption_pending())
            return long(done);
    }
    return long(done);
}

unsigned ready(vfs::File& file) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    unsigned result = 0;
    if (endpoint.input) {
        LockedIrq guard(endpoint.input->lock);
        if (endpoint.input->has_bytes() || endpoint.input->reader_closed)
            result |= TU_POLLIN;
        // EOF is readable even when the opposite direction is still open.
        // Keep reporting buffered data together with the half-close indication.
        if (endpoint.transport->kind == TransportKind::stream &&
            (endpoint.input->reader_closed || endpoint.input->writer_closed))
            result |= TU_POLLIN | TU_POLLRDHUP;
        else if (endpoint.input->writer_closed &&
                 endpoint.transport->kind != TransportKind::datagram &&
                 (file.operations != &fifo_operations ||
                  file.fifo_writer_epoch !=
                      static_cast<NamedPipe*>(endpoint.transport)->write_opens))
            result |= TU_POLLHUP;
    }
    if (endpoint.output) {
        LockedIrq guard(endpoint.output->lock);
        const auto needed = endpoint.output->pipe ? copy_chunk
                            : byte_stream(*endpoint.transport)
                                ? 1u
                                : record_header_bytes + endpoint.reply_bytes;
        if (endpoint.output->reader_closed || endpoint.output->writer_closed) {
            result |= TU_POLLERR;
            if (result & TU_POLLRDHUP)
                result |= TU_POLLHUP;
        } else if (endpoint.output->room() >= needed)
            result |= TU_POLLOUT;
    }
    auto& transport = *endpoint.transport;
    if (auto* port = render_port(transport))
        result |= port->ready(&endpoint != transport.endpoints);
    return result;
}

PollSource* source(vfs::File& file) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    auto& transport = *endpoint.transport;
    if (split_events(transport) && &endpoint == &transport.endpoints[1])
        return &static_cast<Duplex&>(transport).peer_events;
    return &transport.events;
}

void stat(vfs::File& file, tunix_stat& out) {
    auto& transport = *static_cast<Endpoint*>(file.context)->transport;
    out.st_mode = (transport.kind == TransportKind::pipe ? 0010000u : 0140000u) | 0600;
    out.st_uid = transport.uid;
    out.st_gid = transport.gid;
    out.st_nlink = 1;
    out.st_blksize = copy_chunk;
}

long read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    return read_data(file, transfer, bytes, 0);
}

long write(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    return write_data(file, transfer, bytes, 0);
}

struct Message {
    user::Process* process;
    uintptr_t address;
    tunix_msghdr header;
    user::IoVectors vectors;
    unsigned flags;
    bool delivered = false;
};

bool message_copy(Message& message, size_t offset, void* data, size_t count, bool output) {
    auto* bytes = static_cast<uint8_t*>(data);
    for (unsigned i = 0; i < message.header.iovlen && count; ++i) {
        const auto& vector = message.vectors[i];
        if (offset >= vector.length) {
            offset -= vector.length;
            continue;
        }
        const auto part = count < vector.length - offset ? count : vector.length - offset;
        if (vector.base > UINTPTR_MAX - offset)
            return false;
        const auto address = vector.base + offset;
        if (output ? !user::copy_to(*message.process->space, address, bytes, part)
                   : !user::copy_from(*message.process->space, bytes, address, part))
            return false;
        count -= part;
        bytes += part;
        offset = 0;
    }
    return !count;
}

long deliver_message(vfs::Transfer& transfer, const Payload& payload, SocketRights* attached,
                     bool truncated) {
    auto& message = *static_cast<Message*>(transfer.context);
    ReceivedControl control(message.header.controllen,
                            payload.sender.pid ? &payload.sender : nullptr, attached);

    struct Output {
        Message& message;
        vfs::Transfer& transfer;
        const Payload& payload;
        const ReceivedControl& control;
        bool truncated;
    } output{message, transfer, payload, control, truncated};

    const auto result = vfs::install_received(
        *message.process->files, attached ? attached->descriptors() : nullptr, control.wanted,
        message.flags & TU_MSG_CMSG_CLOEXEC,
        [](void* pointer, const int* descriptors, unsigned count) {
            auto& output = *static_cast<Output*>(pointer);
            auto& message = output.message;
            if (!output.payload.copy(output.transfer))
                return false;
            auto header = message.header;
            header.namelen = 0;
            header.flags = output.truncated ? TU_MSG_TRUNC : 0;
            if (!output.control.copy(*message.process->space, header, descriptors, count))
                return false;
            return user::copy_to(*message.process->space, message.address, &header, sizeof(header));
        },
        &output);
    if (result >= 0)
        message.delivered = true;
    return result;
}

const vfs::Operations operations{read, write, nullptr, release, ready, source, stat, true};
// Pipes and explicitly byte-only socket pairs are leaves in the descriptor
// graph. Both ends are immutable leaves before publication. sendmsg checks
// this same operations identity before admitting any ancillary references.
const vfs::Operations leaf_operations{read,   write, nullptr, release, ready,
                                      source, stat,  true,    true};
const vfs::Operations service_operations{read, write, nullptr, release, ready, source,
                                         stat, true,  false,   nullptr, true};

bool transport_file(const vfs::File& file) {
    return file.operations == &operations || file.operations == &service_operations ||
           file.operations == &leaf_operations;
}
}

render_queues::Port* render_queues::resolve(user::Process& process, vfs::File& file, unsigned& side,
                                            PollSource*& peer) {
    if (file.operations != &service_operations)
        return nullptr;
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    auto& transport = *endpoint.transport;
    const auto& server = transport.endpoints[1];
    auto* port = render_port(transport);
    if (!port)
        return nullptr;

    side = &endpoint == &server;
    if (side ? server.service_peer.provider != process.incarnation ||
                   !device::may_publish_render(process)
             : !image_owner(endpoint))
        return nullptr;
    auto& duplex = static_cast<Duplex&>(transport);
    peer = side ? &transport.events : &duplex.peer_events;
    return port;
}

bool worker_transport(const vfs::File& file) {
    if (file.operations != &operations)
        return false;
    const auto& endpoint = *static_cast<const Endpoint*>(file.context);
    return endpoint.transport->socket_pair;
}

// Only anonymous pipes and the relay's packet pair can cross this boundary.
// Reject authority-bearing service connections even if placed in slots 0-2.
bool account_transport(const vfs::File& file, bool relay) {
    if (file.operations != (relay ? &operations : &leaf_operations))
        return false;
    const auto& endpoint = *static_cast<const Endpoint*>(file.context);
    const auto& transport = *endpoint.transport;
    return relay ? transport.socket_pair && transport.kind == TransportKind::packet
                 : transport.kind == TransportKind::pipe;
}

namespace {
void close_fifo(vfs::File& file) {
    auto* end = static_cast<Endpoint*>(file.context);
    if (!end)
        return; // Rejected before joining the rendezvous.
    auto& state = *static_cast<NamedPipe*>(end->transport);
    auto& gate = *file.node->metadata_lock;
    if (!gate.lock())
        debug::panic("fifo", "invalid close context");
    {
        LockedIrq guard(state.queue.lock);
        if (end->input)
            state.queue.reader_closed = !--state.readers;
        if (end->output)
            state.queue.writer_closed = !--state.writers;
    }
    changed(state, state.queue);
    const bool last = !state.readers && !state.writers;
    if (last)
        file.node->fifo_state = nullptr;
    gate.unlock();
    if (last) {
        state.backing.release();
        ipc::funded::deallocate(&state);
    }
}

long open_fifo(vfs::File& file, unsigned flags, const security::Credentials& credentials) {
    auto& gate = *file.node->metadata_lock;
    const auto mode = flags & TU_O_ACCMODE;
    if (!gate.lock())
        return -TU_EINVAL;
    auto* state = static_cast<NamedPipe*>(file.node->fifo_state);
    if ((flags & TU_O_NONBLOCK) && mode == TU_O_WRONLY && (!state || !state->readers)) {
        gate.unlock();
        return -TU_ENXIO;
    }
    if (!state) {
        auto* storage = ipc::funded::allocate(sizeof(NamedPipe), alignof(NamedPipe));
        if (!storage) {
            gate.unlock();
            return -TU_ENOMEM;
        }
        state = new (storage) NamedPipe{};
        const bool privileged = user::may_administer_machine(*user::current_task()->process);
        if (const auto error = state->backing.initialize(credentials.user.real, privileged)) {
            ipc::funded::deallocate(state);
            gate.unlock();
            return error;
        }
        state->queue.pipe = &state->backing;
        state->kind = TransportKind::pipe;
        for (unsigned i = 0; i < 3; ++i)
            state->ends[i] = {state, i == TU_O_WRONLY ? nullptr : &state->queue,
                              i == TU_O_RDONLY ? nullptr : &state->queue};
        file.node->fifo_state = state;
    }
    auto& end = state->ends[mode];
    file.context = &end;

    struct Peer {
        NamedPipe& state;
        bool writer;
        uint64_t generation;
    };

    Peer peer{*state, mode == TU_O_RDONLY, 0};
    bool found;
    {
        LockedIrq guard(state->queue.lock);
        if (end.input) {
            ++state->readers;
            ++state->read_opens;
        }
        if (end.output) {
            ++state->writers;
            ++state->write_opens;
        }
        state->queue.reader_closed = !state->readers;
        state->queue.writer_closed = !state->writers;
        // An initial reader sees EOF but no POLLHUP until it has had a writer.
        file.fifo_writer_epoch = state->writers ? state->write_opens - 1 : state->write_opens;
        found = state->readers && state->writers;
        peer.generation = peer.writer ? state->write_opens : state->read_opens;
    }
    gate.unlock();
    state->connected.wake_all();
    changed(*state, state->queue);
    if (found || (flags & TU_O_NONBLOCK))
        return 0;
    // Remember a peer even if it completed its open and closed before we ran.
    user::InterruptWait registration(state->connected);
    auto result = state->connected.wait(
        [](void* arg) {
            auto& peer = *static_cast<Peer*>(arg);
            LockedIrq guard(peer.state.queue.lock);
            return (peer.writer ? peer.state.write_opens : peer.state.read_opens) !=
                   peer.generation;
        },
        &peer, UINT64_MAX, true);
    return result == thread::WaitResult::ready ? 0 : -TU_EINTR;
}
}

const vfs::Operations fifo_operations{.read = read,
                                      .write = write,
                                      .ioctl = nullptr,
                                      .release = close_fifo,
                                      .ready = ready,
                                      .source = source,
                                      .open_unlocked = open_fifo};

long pipe_capacity(vfs::File& file, bool resize, uint64_t bytes, bool privileged) {
    if (!transport_file(file) && file.operations != &fifo_operations)
        return -TU_EINVAL;
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    if (endpoint.transport->kind != TransportKind::pipe)
        return -TU_EINVAL;
    auto& queue = *(endpoint.input ? endpoint.input : endpoint.output);
    if (!resize) {
        LockedIrq guard(queue.lock);
        return queue.capacity();
    }
    // Round to a power of two that also fits fcntl's positive int result.
    if (bytes > (uint64_t(1) << 30))
        return -TU_EINVAL;
    auto capacity = unsigned(bytes < pipe_page ? pipe_page : bytes);
    if (capacity & (capacity - 1))
        capacity = 1u << (32 - __builtin_clz(capacity));
    auto& backing = *queue.pipe;
    if (!backing.resize_gate.lock())
        return -TU_EINTR;

    struct Unlock {
        thread::Mutex& gate;

        ~Unlock() {
            gate.unlock();
        }
    } unlock{backing.resize_gate};

    const auto slots = capacity / pipe_page;
    const auto old_slots = backing.slots;
    if (slots == old_slots)
        return capacity;
    if (!privileged && slots > old_slots && capacity > tuning::get(tuning::pipe_max_size))
        return -TU_EPERM;
    auto* replacement = backing.prepare_index(slots);
    if (!replacement)
        return -TU_ENOMEM;
    {
        user::InterruptWait registration(queue.reader_available);
        const auto result = queue.reader_available.wait(
            [](void* pointer) {
                auto& queue = *static_cast<Queue*>(pointer);
                LockedIrq guard(queue.lock);
                if (queue.reader_busy) {
                    queue.reader_contended = true;
                    return false;
                }
                queue.resizing = true;
                return true;
            },
            &queue, UINT64_MAX, true);
        if (result != thread::WaitResult::ready) {
            ipc::funded::deallocate(replacement);
            return -TU_EINTR;
        }
    }

    // Writers now see no available room, and readers cannot acquire the head.
    // Reorder frame numbers outside the IRQ-masked queue lock. Data stays put.
    const auto offset = queue.head % pipe_page;
    const auto first = queue.head / pipe_page;
    const auto used_slots = (offset + queue.used + pipe_page - 1) / pipe_page;
    long result = capacity;
    if (used_slots > slots)
        result = -TU_EBUSY;
    else if (!user::resize_pipe_pages(*backing.owner, old_slots, slots, privileged))
        result = -TU_EPERM;
    else
        for (unsigned i = 0; i < used_slots; ++i)
            replacement[i] = backing.frames[(first + i) % old_slots];

    {
        LockedIrq guard(queue.lock);
        if (result > 0) {
            auto* old = backing.frames;
            backing.frames = replacement;
            replacement = old;
            backing.slots = slots;
            queue.head = offset;
        }
        queue.resizing = false;
    }
    ipc::funded::deallocate(replacement);
    if (file.operations != &fifo_operations)
        discard_closed(queue);
    queue.reader_available.wake_all();
    changed(*endpoint.transport, queue);
    return result;
}

bool bind_live_transport(vfs::File& file, user::Process& owner, unsigned reply_bytes,
                         uint64_t grant, SeatBinding binding) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    LockedIrq guard(lease_lock);
    if (grant && !current_epoch(binding, grant))
        return false;
    // Membership in either list requires release_endpoint() to unlink both.
    // Decide the binding exactly once. A seat lease must never outlive its
    // containing endpoint even if the client closes before seat revocation.
    endpoint.binding = ClientBinding::live;
    endpoint.bound_process = owner.incarnation;
    endpoint.bound_image = owner.image_epoch;
    endpoint.display_grant = grant;
    endpoint.transport->endpoints[1].reply_bytes = reply_bytes;
    link_lease(owner.transport_leases, endpoint.image_lease);
    if (grant)
        link_lease(connections(binding), endpoint.seat_lease);
    return true;
}

void bind_seat_transport(vfs::File& file, user::Process& owner) {
    bind_live_transport(file, owner, 0);
#if TUNIX_KEY_LATENCY_PROFILE
    static_cast<Endpoint*>(file.context)->trace_seat = true;
#endif
}

// Close the transport even when a fork retained an FD. Provider-specific
// retirement (e.g. fencing a scanout, stopping a mic) follows the hangup.
void withdraw_stale_seat_transports(SeatBinding binding) {
    for (;;) {
        Endpoint* retired = nullptr;
        {
            LockedIrq guard(lease_lock);
            for (auto* lease = connections(binding); lease; lease = lease->next) {
                auto* endpoint = reinterpret_cast<Endpoint*>(reinterpret_cast<char*>(lease) -
                                                             offsetof(Endpoint, seat_lease));
                if (current_epoch(binding, endpoint->display_grant))
                    continue;
                unlink_lease(*lease);
                __atomic_add_fetch(&endpoint->transport->references, 1u, __ATOMIC_RELAXED);
                retired = endpoint;
                break;
            }
        }
        if (!retired)
            return;
        close_endpoint(*retired);
        put_transport(*retired->transport);
    }
}

// An inherited FD can keep a file alive after its owner exits. Close the
// transport on image retirement even in that case. The temporary transport
// reference keeps the embedded endpoint alive while queued rights are dropped.
void retire_image_transports(user::Process& owner) {
    // Exec has excluded enrollment and final exit has no remaining tasks.
    // Most processes have no live connections and need no registry lock here.
    if (!__atomic_load_n(&owner.transport_leases, __ATOMIC_ACQUIRE))
        return;
    for (;;) {
        Endpoint* endpoint;
        {
            LockedIrq guard(lease_lock);
            auto* first = owner.transport_leases;
            if (!first)
                return;
            endpoint = reinterpret_cast<Endpoint*>(reinterpret_cast<char*>(first) -
                                                   offsetof(Endpoint, image_lease));
            unlink_lease(*first);
            __atomic_add_fetch(&endpoint->transport->references, 1u, __ATOMIC_RELAXED);
        }
        close_endpoint(*endpoint);
        put_transport(*endpoint->transport);
    }
}

void bind_image_transport(vfs::File& file, const tunix_service_peer& peer) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    endpoint.bound_process = peer.incarnation;
    endpoint.bound_image = peer.image;
    endpoint.binding = (peer.flags & TUNIX_SERVICE_PEER_REMOTE_AUTH) ? ClientBinding::profile
                                                                     : ClientBinding::process_image;
}

void bind_service_transport(vfs::File& file) {
    if (file.operations != &operations || file.slots) {
        debug::panic("ipc", "service transport already published");
    }
    file.operations = &service_operations;
}

void revoke_private_transport(vfs::File& file) {
    if (file.operations != &service_operations)
        debug::panic("ipc", "invalid private transport retirement");
    close_endpoint(*static_cast<Endpoint*>(file.context));
}

long create_transport(unsigned flags, TransportKind kind, vfs::File* (&files)[2],
                      SocketMemoryBudget* accounting, bool anonymous_pair) {
    files[0] = files[1] = nullptr;
    if (flags & ~(TU_O_NONBLOCK | TU_O_CLOEXEC))
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    const auto authority = user::credentials(process);
    const bool pipe = kind == TransportKind::pipe;
    if (!pipe && !accounting)
        accounting = &copied_transport_accounting;
    const bool standalone = anonymous_pair && kind == TransportKind::stream;
    const bool packet = kind == TransportKind::packet;
    const auto bytes = pipe         ? sizeof(Pipe)
                       : standalone ? sizeof(StreamPair)
                       : packet     ? sizeof(PacketPair)
                                    : sizeof(Duplex);
    static_assert(alignof(PacketPair) <= alignof(StreamPair));
    const auto allocation = bytes + 2 * sizeof(vfs::File);
    if (accounting && !accounting->charge(allocation))
        return -TU_ENFILE;
    auto* storage = ipc::funded::allocate(bytes, alignof(StreamPair));
    if (!storage) {
        if (accounting)
            accounting->uncharge(allocation);
        return -TU_ENOMEM;
    }
    Transport* common;
    Queue* forward;
    Queue* reverse = nullptr;
    if (pipe) {
        auto* single = new (storage) Pipe{};
        const bool privileged = user::may_administer_machine(process);
        if (const auto error = single->backing.initialize(authority.user.real, privileged)) {
            if (accounting)
                accounting->uncharge(allocation);
            ipc::funded::deallocate(single);
            return error;
        }
        common = single;
        forward = &single->queue;
        forward->pipe = &single->backing;
    } else {
        Duplex* duplex;
        if (standalone) {
            auto* pair = new (storage) StreamPair{};
            pair->creator_uid = authority.user.real;
            duplex = pair;
        } else if (packet)
            duplex = new (storage) PacketPair{};
        else
            duplex = new (storage) Duplex{};
        common = duplex;
        for (auto& queue : duplex->queues) {
            queue.accounting = accounting;
            queue.peer_limit = tuning::get(tuning::socket_wmem_default);
        }
        forward = &duplex->queues[0];
        reverse = &duplex->queues[1];
    }
    auto& transport = *common;
    transport.accounting = accounting;
    transport.allocation = allocation;
    transport.uid = authority.user.effective;
    transport.gid = authority.group.effective;
    transport.kind = kind;
    transport.socket_pair = anonymous_pair;
    tunix_login_peer login{};
    if (!pipe)
        user::login_peer_snapshot(process, login);
    transport.endpoints[0] = {&transport, pipe ? forward : reverse, pipe ? nullptr : forward};
    transport.endpoints[1] = {&transport, pipe ? nullptr : forward, pipe ? forward : reverse};
    for (auto& endpoint : transport.endpoints) {
        endpoint.peer = {int32_t(process.pid), pipe ? authority.user.effective : login.uid,
                         pipe ? authority.group.effective : login.gid};
        endpoint.login_peer = login;
    }
    for (unsigned i = 0; i < 2; ++i) {
        auto* buffer = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
        if (!buffer)
            break;
        files[i] = new (buffer) vfs::File{};
        files[i]->operations = pipe ? &leaf_operations : &operations;
        files[i]->context = &transport.endpoints[i];
        files[i]->flags =
            (flags & TU_O_NONBLOCK) | (pipe ? (i ? TU_O_WRONLY : TU_O_RDONLY) : TU_O_RDWR);
    }
    if (files[0] && files[1])
        return 0;
    // Dropping the second endpoint frees the transport.
    if (files[0])
        vfs::put(files[0]);
    else
        release_endpoint(transport.endpoints[0]);
    if (files[1])
        vfs::put(files[1]);
    else
        release_endpoint(transport.endpoints[1]);
    files[0] = files[1] = nullptr;
    return -TU_ENOMEM;
}

direct::Pair* direct::prepare(vfs::File& file, uint32_t uid) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    if (endpoint.transport->kind != TransportKind::stream)
        return nullptr;
    auto& transport = static_cast<Duplex&>(*endpoint.transport);
    auto* link = direct::Pair::create(uid, transport.events);
    if (!link)
        return nullptr;
    // Pathname connections prepare before publication. Anonymous endpoints
    // can already have waiters, half closes and credential requirements.
    // Preserve each queue's state, including any older kernel prefix.
    if (stream_pair(transport)) {
        link->peer_events = &static_cast<StreamPair&>(transport).peer_events;
        auto& first = link->signals().end[0];
        auto& second = link->signals().end[1];
        transport.events.waiter_counters(&first.poll_read, &first.poll_write);
        link->peer_events->waiter_counters(&second.poll_read, &second.poll_write);
    }
    for (unsigned i = 0; i < 2; ++i) {
        auto& queue = transport.queues[i];
        auto& lane = link->lanes[i];
        lane.lock = &queue.lock;
        lane.readable = &queue.readable;
        lane.writable = &queue.writable;
        lane.used = &queue.used;
        lane.limit = &queue.peer_limit;
        LockedIrq guard(queue.lock);
        lane.source->limit = queue.peer_limit;
        lane.credentials = queue.passcred;
        lane.closed = queue.reader_closed || queue.writer_closed;
        __atomic_store_n(&queue.lane, &lane, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&transport.direct_pair, link, __ATOMIC_RELEASE);
    if (stream_pair(transport))
        link->notify(); // Re-arm any waiters predating installation.
    return link;
}

bool direct::anonymous(const vfs::File& file) {
    return transport_file(file) &&
           stream_pair(*static_cast<const Endpoint*>(file.context)->transport);
}

direct::Pair* direct::offer(vfs::File& file, unsigned& side) {
    auto& transport = *static_cast<Endpoint*>(file.context)->transport;
    auto& stream = static_cast<StreamPair&>(transport);
    if (!stream.setup.lock())
        return nullptr;
    auto* link = pair(file, side);
    if (stream.offered && !link)
        link = prepare(file, stream.creator_uid);
    stream.setup.unlock();
    return link;
}

direct::Pair* direct::pair(vfs::File& file, unsigned& side) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    if (endpoint.transport->kind != TransportKind::stream)
        return nullptr;
    side = unsigned(&endpoint != endpoint.transport->endpoints);
    return __atomic_load_n(&static_cast<Duplex&>(*endpoint.transport).direct_pair,
                           __ATOMIC_ACQUIRE);
}

vfs::File*& transport_pending_link(vfs::File& file) {
    return static_cast<Endpoint*>(file.context)->pending_next;
}

void set_peer(vfs::File& file, const tunix_ucred& peer) {
    static_cast<Endpoint*>(file.context)->peer = peer;
}

const tunix_ucred& transport_peer(const vfs::File& file) {
    return static_cast<const Endpoint*>(file.context)->peer;
}

const tunix_login_peer& transport_login_peer(const vfs::File& file) {
    return static_cast<const Endpoint*>(file.context)->login_peer;
}

void set_login_peer(vfs::File& file, const tunix_login_peer& peer) {
    static_cast<Endpoint*>(file.context)->login_peer = peer;
}

bool snapshot_service_peer(const vfs::File& file, tunix_login_peer& login,
                           tunix_service_peer& service, uint64_t& seat) {
    if (file.operations != &service_operations)
        return false;
    const auto& endpoint = *static_cast<const Endpoint*>(file.context);
    // Both records are immutable after endpoint publication. The owning File
    // pin supplies lifetime; no queue lock or process lookup is needed.
    login = endpoint.login_peer;
    service = endpoint.service_peer;
    seat = endpoint.display_grant;
    return true;
}

void set_service_peer(vfs::File& file, const tunix_service_peer& peer, uint64_t display_grant) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    endpoint.service_peer = peer;
    endpoint.display_grant = display_grant;
}

long create_pair(uintptr_t address, unsigned flags, TransportKind kind) {
    vfs::File* files[2];
    const bool data_only = kind == TransportKind::stream && (flags & TU_SOCK_DATA_ONLY);
    if (data_only)
        flags &= ~TU_SOCK_DATA_ONLY;
    const auto error = create_transport(flags, kind, files, nullptr, true);
    if (error)
        return error;
    if (data_only)
        files[0]->operations = files[1]->operations = &leaf_operations;

    struct Output {
        user::Space* space;
        uintptr_t address;
    } output{user::current_task()->process->space, address};

    vfs::Transfer transfer{&output,
                           [](void* pointer, size_t offset, const void* data, size_t count) {
                               auto& output = *static_cast<Output*>(pointer);
                               return offset <= UINTPTR_MAX - output.address &&
                                      user::copy_to(*output.space, output.address + offset, data,
                                                    count);
                           },
                           nullptr};
    const auto result = vfs::install_pair(*user::current_task()->process->files, *files[0],
                                          *files[1], flags & TU_O_CLOEXEC, transfer);
    vfs::put(files[0]);
    vfs::put(files[1]);
    return result;
}

long socket_pair(int domain, int type, int protocol, uintptr_t address) {
    if (domain != TU_AF_UNIX)
        return -TU_EAFNOSUPPORT;
    constexpr unsigned options = TU_O_NONBLOCK | TU_O_CLOEXEC | TU_SOCK_DATA_ONLY;
    const unsigned flags = unsigned(type) & options;
    const auto kind = unsigned(type) & ~options;
    if ((kind != TU_SOCK_STREAM && kind != TU_SOCK_SEQPACKET && kind != TU_SOCK_DGRAM) || protocol)
        return -TU_EPROTONOSUPPORT;
    return create_pair(address, flags,
                       kind == TU_SOCK_STREAM  ? TransportKind::stream
                       : kind == TU_SOCK_DGRAM ? TransportKind::datagram
                                               : TransportKind::packet);
}

void shutdown_socket(vfs::File& file, int how, bool drain) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    // A render submission requires a response on this same connection.
    // Losing either direction stops both rings before the socket wakes its
    // waiters. Pending work may already have been accepted by the driver.
    if (auto* port = render_port(*endpoint.transport))
        port->revoke();
    if (how != 0) {
        LockedIrq guard(endpoint.output->lock);
        endpoint.output->stop_direct();
        endpoint.output->writer_closed = true;
    }
    if (how != 1) {
        {
            LockedIrq guard(endpoint.input->lock);
            endpoint.input->stop_direct();
            endpoint.input->reader_closed = true;
        }
        if (drain)
            discard_closed(*endpoint.input);
        changed(*endpoint.transport, *endpoint.input);
    }
    if (how != 0)
        changed(*endpoint.transport, *endpoint.output);
}

long socket_shutdown(int descriptor, int how) {
    if (how < 0 || how > 2)
        return -TU_EINVAL;
    vfs::File* file;
    const auto error =
        vfs::get(*user::current_task()->process->files, descriptor, TU_RIGHT_SOCKET_CONTROL, file);
    if (error)
        return error;
    const bool valid =
        transport_file(*file) && socket(*static_cast<Endpoint*>(file->context)->transport);
    if (valid && !image_owner(*static_cast<Endpoint*>(file->context))) {
        vfs::put(file);
        return -TU_EPERM;
    }
    if (valid)
        shutdown_socket(*file, how, true);
    vfs::put(file);
    return valid ? 0 : -TU_ENOTSOCK;
}

long service_peer(int descriptor, tunix_service_peer& result) {
    vfs::File* file;
    const auto error =
        vfs::get(*user::current_task()->process->files, descriptor, TU_RIGHT_SOCKET_CONTROL, file);
    if (error)
        return error;
    long status = -TU_ENOTSOCK;
    if (transport_file(*file)) {
        const auto& endpoint = *static_cast<Endpoint*>(file->context);
        if (!endpoint.display_grant || usb::seat::current_display_grant(endpoint.display_grant)) {
            result = endpoint.service_peer;
            status = 0;
        } else {
            status = -TU_ESTALE;
        }
    }
    vfs::put(file);
    return status;
}

static unsigned socket_buffer_hint(int requested, uint64_t maximum, unsigned minimum) {
    // Linux clamps the unsigned request before doubling the advertised size.
    auto bytes = unsigned(requested) < maximum ? unsigned(requested) : unsigned(maximum);
    if (bytes > INT32_MAX / 2)
        bytes = INT32_MAX / 2;
    return bytes * 2 < minimum ? minimum : bytes * 2;
}

unsigned socket_send_buffer(int requested) {
    return socket_buffer_hint(requested, tuning::get(tuning::socket_wmem_max), 4608);
}

unsigned socket_receive_buffer(int requested) {
    return socket_buffer_hint(requested, tuning::get(tuning::socket_rmem_max), 2304);
}

unsigned transport_send_buffer(vfs::File& file) {
    auto& queue = *static_cast<Endpoint*>(file.context)->output;
    LockedIrq guard(queue.lock);
    return queue.peer_limit;
}

void set_transport_passcred(vfs::File& file, bool enabled) {
    auto& queue = *static_cast<Endpoint*>(file.context)->input;
    LockedIrq guard(queue.lock);
    queue.passcred = enabled;
    if (auto* lane = queue.lane) {
        // Bytes accepted before the transition remain ahead of every
        // stamped record and are never labelled with a guessed identity.
        lane->credentials = enabled;
        if (enabled)
            lane->seal();
        else
            lane->resume();
    }
}

void set_transport_send_buffer(vfs::File& file, unsigned bytes, bool unpublished) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    {
        LockedIrq guard(endpoint.output->lock);
        endpoint.output->peer_limit = bytes;
        if (auto* lane = endpoint.output->lane) {
            lane->seal();
            __atomic_store_n(&lane->source->limit, bytes, __ATOMIC_RELEASE);
            lane->resume();
        }
    }
    if (!unpublished)
        changed(*endpoint.transport, *endpoint.output);
}

// Only anonymous streams use this entry. Listener policy and credentials
// for pathname sockets remain with the local socket wrapper.
static long stream_option(vfs::File& file, int option, uintptr_t value, uintptr_t length,
                          bool set) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    auto& stream = static_cast<StreamPair&>(*endpoint.transport);
    auto& space = *user::current_task()->process->space;
    int state = 0;
    if (set) {
        if (option == TU_SO_STREAM_INFO)
            return -TU_ENOPROTOOPT;
        if (length != sizeof(state))
            return -TU_EINVAL;
        if (!user::copy_from(space, &state, value, sizeof(state)))
            return -TU_EFAULT;
        if (option == TU_SO_PASSCRED) {
            set_transport_passcred(file, state != 0);
            return 0;
        }
        if (state != 0 && state != 1)
            return -TU_EINVAL;
        if (!stream.setup.lock())
            return -TU_EINTR;
        const bool available = !stream.direct_pair;
        if (available)
            stream.offered = state;
        stream.setup.unlock();
        return available ? 0 : -TU_EBUSY;
    }

    tunix_unix_stream_info info{};
    const void* data = &state;
    uint32_t bytes = sizeof(state);
    if (option == TU_SO_PASSCRED) {
        LockedIrq guard(endpoint.input->lock);
        state = endpoint.input->passcred;
    } else {
        if (!stream.setup.lock())
            return -TU_EINTR;
        state = stream.offered;
        stream.setup.unlock();
        if (option == TU_SO_STREAM_INFO) {
            info.eligible = state;
            direct::inspect(file, info);
            data = &info;
            bytes = sizeof(info);
        }
    }
    uint32_t supplied;
    if (!user::copy_from(space, &supplied, length, sizeof(supplied)))
        return -TU_EFAULT;
    if (supplied < bytes)
        bytes = supplied;
    return (!bytes || user::copy_to(space, value, data, bytes)) &&
                   user::copy_to(space, length, &bytes, sizeof(bytes))
               ? 0
               : -TU_EFAULT;
}

long socket_name(int descriptor, uintptr_t address, uintptr_t length) {
    auto& process = *user::current_task()->process;
    vfs::File* file;
    if (const auto error = vfs::get(*process.files, descriptor, TU_RIGHT_SOCKET_CONTROL, file))
        return error;
    const bool unnamed =
        transport_file(*file) && socket(*static_cast<Endpoint*>(file->context)->transport);
    vfs::put(file);
    if (!unnamed)
        return -TU_ENOTSOCK;

    const uint16_t family = TU_AF_UNIX;
    const uint32_t size = sizeof(family);
    uint32_t capacity;
    auto& space = *process.space;
    if (!user::copy_from(space, &capacity, length, sizeof(capacity)) ||
        (capacity && !user::copy_to(space, address, &family, capacity < size ? capacity : size)) ||
        !user::copy_to(space, length, &size, sizeof(size)))
        return -TU_EFAULT;
    return 0;
}

long socket_option(int descriptor, int level, int option, uintptr_t value, uintptr_t length,
                   bool set) {
    auto& process = *user::current_task()->process;
    vfs::File* file;
    const auto error = vfs::get(*process.files, descriptor, TU_RIGHT_SOCKET_CONTROL, file);
    if (error)
        return error;
    long result = -TU_ENOTSOCK;
    if (transport_file(*file)) {
        auto& endpoint = *static_cast<Endpoint*>(file->context);
        auto& transport = *endpoint.transport;
        if (set && !image_owner(endpoint)) {
            vfs::put(file);
            return -TU_EPERM;
        }
        if (socket(transport)) {
            result = -TU_ENOPROTOOPT;
            if (level == TU_SOL_SOCKET && stream_pair(transport) &&
                (option == TU_SO_DIRECT_IO || option == TU_SO_STREAM_INFO ||
                 option == TU_SO_PASSCRED))
                result = stream_option(*file, option, value, length, set);
            if (set && level == TU_SOL_SOCKET && option == TU_SO_SNDBUF) {
                int requested;
                if (length < sizeof(requested))
                    result = -TU_EINVAL;
                else if (!user::copy_from(*process.space, &requested, value, sizeof(requested)))
                    result = -TU_EFAULT;
                else {
                    set_transport_send_buffer(*file, socket_send_buffer(requested));
                    result = 0;
                }
            }
            if (!set && level == TU_SOL_SOCKET &&
                (option == TU_SO_SNDBUF || option == TU_SO_PEERCRED || option == TU_SO_TYPE ||
                 option == TU_SO_ERROR || option == TUNIX_SO_SERVICE_PEER ||
                 option == TUNIX_SO_LOGIN_PEER || option == TUNIX_SO_RENDER_PROVIDER)) {
                const int kind = transport.kind == TransportKind::stream     ? TU_SOCK_STREAM
                                 : transport.kind == TransportKind::datagram ? TU_SOCK_DGRAM
                                                                             : TU_SOCK_SEQPACKET;
                const int integer = option == TU_SO_SNDBUF ? int(transport_send_buffer(*file))
                                    : option == TU_SO_TYPE ? kind
                                                           : 0;
                const void* data = option == TU_SO_PEERCRED
                                       ? static_cast<const void*>(&endpoint.peer)
                                       : static_cast<const void*>(&integer);
                uint32_t size = option == TU_SO_PEERCRED ? sizeof(endpoint.peer) : sizeof(integer);
                // The accepted endpoint's attestation is immutable after
                // publication. Expose only the lookup result to the client.
                uint64_t renderer = 0;
                if (option == TUNIX_SO_RENDER_PROVIDER) {
                    const auto& peer = transport.endpoints[1].service_peer;
                    if (&endpoint == transport.endpoints && peer.flags == TUNIX_SERVICE_PEER_RENDER)
                        renderer = peer.provider;
                    data = &renderer;
                    size = sizeof(renderer);
                }
                if (option == TUNIX_SO_SERVICE_PEER) {
                    data = &endpoint.service_peer;
                    size = sizeof(endpoint.service_peer);
                }
                if (option == TUNIX_SO_LOGIN_PEER) {
                    data = &endpoint.login_peer;
                    size = sizeof(endpoint.login_peer);
                }
                uint32_t supplied;
                result = -TU_EFAULT;
                if (user::copy_from(*process.space, &supplied, length, sizeof(supplied))) {
                    if (supplied < size)
                        size = supplied;
                    if ((!size || user::copy_to(*process.space, value, data, size)) &&
                        user::copy_to(*process.space, length, &size, sizeof(size)))
                        result = 0;
                }
            }
        }
    }
    vfs::put(file);
    return result;
}

long transfer_socket(vfs::File& file, vfs::Transfer& transfer, size_t bytes, unsigned flags,
                     bool sending) {
    if (bytes > INT64_MAX)
        return -TU_EINVAL;
    return !bytes && byte_stream(*static_cast<Endpoint*>(file.context)->transport) ? 0
           : sending ? write_data(file, transfer, bytes, flags)
                     : read_data(file, transfer, bytes, flags);
}

long socket_message(int descriptor, uintptr_t address, size_t bytes, unsigned flags, bool sending) {
    const unsigned supported =
        TU_MSG_DONTWAIT | (sending ? TU_MSG_NOSIGNAL : TU_MSG_PEEK | TU_MSG_TRUNC);
    if (flags & ~supported)
        return -TU_ENOTSUP;
    if (bytes > INT64_MAX)
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    vfs::File* file;
    const auto error =
        vfs::get(*process.files, descriptor, sending ? TU_RIGHT_WRITE : TU_RIGHT_READ, file);
    if (error)
        return error;
    long result = -TU_ENOTSOCK;
    if (transport_file(*file) && socket(*static_cast<Endpoint*>(file->context)->transport)) {
        struct Buffer {
            user::Space* space;
            uintptr_t address;
        } buffer{process.space, address};

        vfs::Transfer transfer{
            &buffer,
            [](void* p, size_t offset, const void* data, size_t count) {
                auto& buffer = *static_cast<Buffer*>(p);
                return offset <= UINTPTR_MAX - buffer.address &&
                       user::copy_to(*buffer.space, buffer.address + offset, data, count);
            },
            [](void* p, size_t offset, void* data, size_t count) {
                auto& buffer = *static_cast<Buffer*>(p);
                return offset <= UINTPTR_MAX - buffer.address &&
                       user::copy_from(*buffer.space, data, buffer.address + offset, count);
            }};
        result = transfer_socket(*file, transfer, bytes, flags, sending);
    }
    vfs::put(file);
    return result;
}

socket_graph::Vertex* socket_graph::target(const vfs::File& file) {
    return worker_transport(file) ? &static_cast<Endpoint*>(file.context)->incoming : nullptr;
}

static bool copy_socket_control(user::Space& space, tunix_msghdr& message, size_t capacity,
                                int type, const void* data, size_t bytes) {
    const tunix_cmsghdr header{sizeof(tunix_cmsghdr) + bytes, TU_SOL_SOCKET, type};
    const auto offset = message.controllen;
    if (offset > capacity || header.length > capacity - offset ||
        offset > UINTPTR_MAX - message.control)
        return false;
    const auto address = message.control + offset;
    const auto room = capacity - offset;
    auto length = header.length;
    const auto aligned = (length + 7) & ~uint64_t(7);
    if (aligned <= room)
        length = aligned;
    if (length > UINTPTR_MAX - address)
        return false;

    // Credentials and a few descriptors fit in a single checked copy. Large
    // transfers copy straight from the reserved slots without another buffer.
    uint8_t local[sizeof(header) + 4 * sizeof(int)]{};
    if (length <= sizeof(local)) {
        x86::copy_ram(local, &header, sizeof(header));
        x86::copy_ram(local + sizeof(header), data, bytes);
        if (!user::copy_to(space, address, local, length))
            return false;
    } else {
        const uint64_t padding = 0;
        if (!user::copy_to(space, address, &header, sizeof(header)) ||
            !user::copy_to(space, address + sizeof(header), data, bytes) ||
            (length != header.length &&
             !user::copy_to(space, address + header.length, &padding, length - header.length)))
            return false;
    }
    message.controllen += length;
    return true;
}

ReceivedControl::ReceivedControl(size_t bytes, const tunix_ucred* source,
                                 const SocketRights* rights)
    : sender(source), capacity(bytes), offered(rights ? rights->count : 0) {
    constexpr size_t cred_size = sizeof(tunix_cmsghdr) + sizeof(tunix_ucred);
    constexpr size_t aligned = (cred_size + 7) & ~size_t(7);
    include_sender = sender && bytes >= cred_size;
    const size_t offset = include_sender ? aligned : 0;
    const size_t room = bytes >= offset + sizeof(tunix_cmsghdr)
                            ? (bytes - offset - sizeof(tunix_cmsghdr)) / sizeof(int)
                            : 0;
    wanted = room < offered ? unsigned(room) : offered;
    // Keep the ordinary truncated-control contract. The record is consumed
    // once (except for peek) and no rejected descriptor gets a table slot.
    if (wanted && !user::confinement::allows(*user::current_task()->process, TU_ALLOW_RECEIVE_FDS))
        wanted = 0;
}

bool ReceivedControl::copy(user::Space& space, tunix_msghdr& header, const int* fds,
                           unsigned count) const {
    if (count < offered || (sender && !include_sender))
        header.flags |= TU_MSG_CTRUNC;
    header.controllen = 0;
    if (include_sender &&
        !copy_socket_control(space, header, capacity, TU_SCM_CREDENTIALS, sender, sizeof(*sender)))
        return false;
    return !count ||
           copy_socket_control(space, header, capacity, TU_SCM_RIGHTS, fds, count * sizeof(int));
}

long collect_socket_rights(user::Process& process, uintptr_t address, size_t bytes,
                           SocketRights*& result, const vfs::File* channel) {
    if (!bytes)
        return 0;
    if (!user::confinement::allows(process, TU_ALLOW_SEND_FDS))
        return -TU_EPERM;

    struct Snapshot {
        uint8_t local[128];
        uint8_t* data = local;
        size_t charged = 0;

        ~Snapshot() {
            if (charged) {
                ipc::funded::deallocate(data);
                local_socket_accounting.uncharge(charged);
            }
        }
    } snapshot;

    if (bytes > sizeof(snapshot.local)) {
        if (bytes >= tuning::get(tuning::socket_optmem_max) ||
            !local_socket_accounting.charge(bytes))
            return -TU_ENOBUFS;
        snapshot.data = static_cast<uint8_t*>(ipc::funded::allocate(bytes, alignof(tunix_cmsghdr)));
        snapshot.charged = bytes;
        if (!snapshot.data)
            return -TU_ENOMEM;
    }
    if (!user::copy_from(*process.space, snapshot.data, address, bytes))
        return -TU_EFAULT;

    // Validate and count from one immutable kernel snapshot before taking any
    // descriptor owners. Multiple SCM_RIGHTS headers share the same limit.
    const auto visit = [&](auto item_descriptors) {
        for (size_t offset = 0; offset < bytes;) {
            tunix_cmsghdr item;
            if (bytes - offset < sizeof(item))
                return -TU_EINVAL;
            x86::copy_ram(&item, snapshot.data + offset, sizeof(item));
            if (item.length < sizeof(item) || item.length > bytes - offset ||
                item.level != TU_SOL_SOCKET || item.type != TU_SCM_RIGHTS ||
                (item.length - sizeof(item)) % sizeof(int))
                return -TU_EINVAL;
            const auto count = unsigned((item.length - sizeof(item)) / sizeof(int));
            if (const int error = item_descriptors(snapshot.data + offset + sizeof(item), count))
                return error;
            const auto advance = (item.length + 7) & ~uint64_t(7);
            if (advance >= bytes - offset)
                break;
            offset += advance;
        }
        return 0;
    };
    unsigned descriptors = 0;
    if (const int error = visit([&](const uint8_t*, unsigned count) {
            if (count > socket_max_rights - descriptors)
                return -TU_EINVAL;
            descriptors += count;
            return 0;
        }))
        return error;
    if (!descriptors)
        return 0;

    SocketRights* rights;
    if (auto error = allocate_control(descriptors, rights))
        return error;
    if (const auto error = visit([&](const uint8_t* input, unsigned count) -> int {
            for (unsigned i = 0; i < count; ++i) {
                int fd;
                x86::copy_ram(&fd, input + i * sizeof(fd), sizeof(fd));
                auto& descriptor = *new (rights->descriptors() + rights->count) vfs::Descriptor{};
                if (const auto error = vfs::get_transfer(*process.files, fd, descriptor, channel))
                    return int(error);
                ++rights->count;
                rights->nested |= worker_transport(*descriptor.file);
            }
            return 0;
        })) {
        release_socket_rights(rights);
        return error;
    }
    if (rights->nested) {
        // Install before copying any payload. A failed send retires the
        // reservation on the same path as a completed or discarded record.
        auto& sender = *static_cast<Endpoint*>(channel->context);
        auto* ends = sender.transport->endpoints;
        auto& receiver = ends[&sender == ends ? 1 : 0];
        if (auto error = socket_graph::reserve(receiver.incoming, *rights)) {
            release_socket_rights(rights);
            return error;
        }
    }
    result = rights;
    return 0;
}

namespace {
long message_header(int descriptor, vfs::File* transport_file_override, uintptr_t address,
                    unsigned flags, bool sending, uint64_t outer_rights) {
    const unsigned supported =
        TU_MSG_DONTWAIT |
        (sending ? TU_MSG_NOSIGNAL : TU_MSG_PEEK | TU_MSG_TRUNC | TU_MSG_CMSG_CLOEXEC);
    if (flags & ~supported)
        return -TU_ENOTSUP;
    auto& process = *user::current_task()->process;
    Message message{&process, address, {}, {}, flags};
    if (!user::copy_from(*process.space, &message.header, address, sizeof(message.header)))
        return -TU_EFAULT;
    auto& header = message.header;
    // Connection-oriented wrappers report no source address through recvmsg.
    // Their local and remote bind addresses remain available through name queries.
    if (sending && (header.name || header.namelen))
        return -TU_ENOTSUP;
    if (header.iovlen > TU_IOV_MAX)
        return -TU_EMSGSIZE;
    if (auto error = message.vectors.snapshot(*process.space, header.iov, header.iovlen))
        return error;
    size_t total = 0;
    for (unsigned i = 0; i < header.iovlen; ++i) {
        if (message.vectors[i].length > INT64_MAX - total)
            return -TU_EINVAL;
        total += message.vectors[i].length;
    }
    vfs::File* file = transport_file_override;
    const uint64_t rights =
        (sending ? TU_RIGHT_WRITE : TU_RIGHT_READ) | (header.controllen ? TU_RIGHT_TRANSFER : 0);
    if (file) {
        if (rights & ~outer_rights)
            return -TU_EPERM;
    } else if (auto error = vfs::get(*process.files, descriptor, rights, file)) {
        return error;
    }
    long result = -TU_ENOTSOCK;
    SocketRights* control = nullptr;
    do {
        if (!transport_file(*file))
            break;
        auto& transport = *static_cast<Endpoint*>(file->context)->transport;
        if (!socket(transport))
            break;
        if (sending && header.controllen) {
            if (file->operations == &leaf_operations) {
                result = -TU_ENOTSUP;
                break;
            }
            result =
                collect_socket_rights(process, header.control, header.controllen, control, file);
            if (result)
                break;
        }
        vfs::Transfer transfer{&message,
                               [](void* p, size_t offset, const void* data, size_t count) {
                                   return message_copy(*static_cast<Message*>(p), offset,
                                                       const_cast<void*>(data), count, true);
                               },
                               [](void* p, size_t offset, void* data, size_t count) {
                                   return message_copy(*static_cast<Message*>(p), offset, data,
                                                       count, false);
                               }};
        if (sending)
            result = write_data(*file, transfer, total, flags, &control);
        else {
            result = !total && byte_stream(transport)
                         ? 0
                         : read_data(*file, transfer, total, flags, deliver_message);
            if (result == 0 && !message.delivered)
                result = deliver_message(transfer, {}, {}, false);
        }
    } while (false);
    release_socket_rights(control);
    if (!transport_file_override)
        vfs::put(file);
    return result;
}
}

long socket_message_header(int descriptor, uintptr_t address, unsigned flags, bool sending) {
    return message_header(descriptor, nullptr, address, flags, sending, 0);
}

long message_socket(vfs::File& file, uintptr_t address, unsigned flags, bool sending,
                    uint64_t outer_rights) {
    return message_header(-1, &file, address, flags, sending, outer_rights);
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "funded.hpp"
#include "local_socket_internal.hpp"
#include "unix_lanes.hpp"

#include <kernel/heap.hpp>
#include <kernel/ipc.hpp>
#include <kernel/local_socket.hpp>
#include <kernel/memory.hpp>
#include <kernel/tuning.hpp>
#include <kernel/vfs_mutation.hpp>
#include <tunix/socket_options.h>
#include "../proc/user_internal.hpp"
#include "../proc/worker.hpp"
#include <new>

namespace kernel::ipc {
SocketMemoryBudget local_socket_accounting;

unsigned listen_backlog(unsigned requested) {
    const unsigned maximum = tuning::get(tuning::socket_somaxconn);
    const unsigned clamped = requested < maximum ? requested : maximum;
    return clamped ? clamped : 1;
}

size_t SocketMemoryBudget::limit() {
    return memory::pages.managed_pages() * (memory::page_size / 128);
}

bool SocketMemoryBudget::charge(size_t bytes) {
    const size_t capacity = limit();
    auto present = __atomic_load_n(&charged_, __ATOMIC_RELAXED);
    do {
        if (present > capacity || bytes > capacity - present)
            return false;
    } while (!__atomic_compare_exchange_n(&charged_, &present, present + bytes, true,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return true;
}

void SocketMemoryBudget::uncharge(size_t bytes) {
    if (__atomic_fetch_sub(&charged_, bytes, __ATOMIC_RELAXED) < bytes)
        debug::panic("ipc", "socket memory charge underflow");
}
}

namespace kernel::local_socket {
namespace detail {

void discard(Packet* packet) {
    while (packet) {
        auto* next = packet->next;
        const size_t charge = packet->allocation();
        ipc::release_socket_rights(packet->rights);
        ipc::funded::deallocate(packet);
        ipc::local_socket_accounting.uncharge(charge);
        packet = next;
    }
}

SpinLock inode_shards[64];

SpinLock& binding_lock(const vfs::Node& node) {
    const uintptr_t address = reinterpret_cast<uintptr_t>(&node);
    return inode_shards[((address >> 4) ^ (address >> 12)) % 64];
}

user::Process& caller() {
    return *user::current_task()->process;
}

constexpr size_t socket_bytes = sizeof(Socket) + sizeof(vfs::File);

Socket& of(vfs::File& file) {
    return *static_cast<Socket*>(file.context);
}

void install_lane(Socket& socket, vfs::File*& file) {
    unsigned side;
    if (auto* link = ipc::direct::pair(*file, side)) {
        socket.direct = true;
        auto& interest = link->signals().end[side];
        socket.events.waiter_counters(&interest.poll_read, &interest.poll_write);
    }
    socket.relay.relay = &socket.events;
    file->operations->source(*file)->subscribe(socket.relay);
    // Publish the immutable connection without requiring the socket
    // lock under a delegating parent's descriptor-table lock.
    __atomic_store_n(&socket.lane, file, __ATOMIC_RELEASE);
    file = nullptr;
}

vfs::File* lane(Socket& socket) {
    LockedIrq guard(socket.lock);
    return socket.lane;
}

void retain(Socket* socket) {
    __atomic_add_fetch(&socket->refs, 1, __ATOMIC_RELAXED);
}

void put(Socket* socket) {
    if (socket && !__atomic_sub_fetch(&socket->refs, 1, __ATOMIC_ACQ_REL)) {
        socket->~Socket();
        ipc::funded::deallocate(socket);
        ipc::local_socket_accounting.uncharge(socket_bytes);
    }
}

Peer::~Peer() {
    put(socket);
}

void notify_writers(Socket& socket) {
    socket.writer.wake_all();
    LockedIrq guard(socket.observer_lock);
    for (auto* observer = socket.observers; observer; observer = observer->observer_next)
        observer->events.notify();
}

void replace_peer(Socket& socket, Socket* new_peer, const Address& address, Peer& retired) {
    retired.socket = socket.peer;
    if (socket.peer) {
        LockedIrq guard(socket.peer->observer_lock);
        *socket.observer_prev = socket.observer_next;
        if (socket.observer_next)
            socket.observer_next->observer_prev = socket.observer_prev;
        socket.observer_prev = nullptr;
        socket.observer_next = nullptr;
    }
    socket.peer = new_peer;
    socket.peer_address = address;
    if (!new_peer)
        return;
    retain(new_peer);
    LockedIrq guard(new_peer->observer_lock);
    socket.observer_prev = &new_peer->observers;
    socket.observer_next = new_peer->observers;
    if (socket.observer_next)
        socket.observer_next->observer_prev = &socket.observer_next;
    new_peer->observers = &socket;
}

Packet* detach_input(Socket& socket) {
    // The admitted reader owns the immutable head across copyout.
    if (socket.reader_busy)
        return nullptr;
    auto* head = socket.head;
    socket.head = socket.tail = nullptr;
    socket.queued_bytes = 0;
    return head;
}

void close_last(vfs::File& file) {
    auto& socket = of(file);
    Peer retired;
    vfs::File* connection;
    {
        LockedIrq guard(socket.lock);
        socket.closed = true;
        if (socket.inode) {
            auto& node = *socket.inode->node;
            LockedIrq binding_guard(binding_lock(node));
            node.local_socket = nullptr;
        }
        replace_peer(socket, nullptr, {}, retired);
        connection = socket.lane;
    }
    if (connection)
        ipc::shutdown_socket(*connection, 2, false);
    socket.reader.wake_all();
    notify_writers(socket);
    socket.events.notify();
}

void release(vfs::File& file) {
    auto* socket = &of(file);
    Packet* packets;
    vfs::File* pending;
    vfs::Path binding;
    {
        LockedIrq guard(socket->lock);
        packets = detach_input(*socket);
        pending = socket->pending;
        socket->pending = nullptr;
        socket->pending_tail = &socket->pending;
        socket->inode.swap(binding);
    }
    // Dropping transferred file owners or an unlinked inode can sleep.
    discard(packets);
    while (pending) {
        auto* next = of(*pending).pending_next;
        vfs::put(pending);
        pending = next;
    }
    if (auto* connection = socket->lane) {
        connection->operations->source(*connection)->unsubscribe(socket->relay);
        if (socket->direct)
            socket->events.waiter_counters(nullptr, nullptr);
        vfs::put(connection);
    }
    put(socket);
}

long decode(user::Space& space, uintptr_t pointer, size_t size, Address& result, bool disconnect) {
    if (size < sizeof(result.family) || size > sizeof(result.family) + TU_UNIX_PATH_MAX)
        return -TU_EINVAL;
    if (!user::copy_from(space, &result, pointer, size))
        return -TU_EFAULT;
    if (!result.family && disconnect)
        return 0;
    if (result.family != TU_AF_UNIX)
        return -TU_EAFNOSUPPORT;
    if (size == sizeof(result.family) || !result.path[0])
        return -TU_EINVAL;
    unsigned used = 0;
    while (used < size - sizeof(result.family) && result.path[used])
        ++used;
    result.path[used] = 0;
    result.length = sizeof(result.family) + used + 1;
    return 0;
}

bool copy_address(const Address& address, uintptr_t to, uint32_t capacity) {
    const size_t size = capacity < address.length ? capacity : address.length;
    return !size || user::copy_to(*caller().space, to, &address, size);
}

long find_peer(const Address& address, Peer& peer) {
    auto& process = caller();
    if (user::capability_mode(process) || !user::confinement::allows(process, TU_ALLOW_PATHS))
        return -TU_EPERM;
    auto authority = user::credentials(process);
    vfs::Path path;
    // The selector holds the original socket inode, not a borrowed host
    // pathname. The worker itself connects and gets its own peer credentials.
    if (!user::confinement::socket_target(process, address.path, path)) {
        if (!user::confinement::allows(process, TU_ALLOW_LOCAL_NAMES))
            return -TU_EPERM;
        if (auto error = vfs::resolve(user::current_directory(process), address.path, path,
                                      &authority, false, true, process.filesystem->mounts))
            return error;
    }
    auto& node = *path->node;
    if ((node.mode & TU_S_IFMT) != TU_S_IFSOCK)
        return -TU_ECONNREFUSED;
    if (!vfs::permitted(node, authority, 2))
        return -TU_EACCES;
    LockedIrq guard(binding_lock(node));
    if (!node.local_socket)
        return -TU_ECONNREFUSED;
    peer.socket = node.local_socket;
    retain(peer.socket);
    return 0;
}

long bind(Socket& socket, const Address& address) {
    auto& process = caller();
    if (user::capability_mode(process) ||
        !user::confinement::allows(process,
                                   TU_ALLOW_PATHS | TU_ALLOW_LOCAL_NAMES | TU_ALLOW_MUTATE_PATHS))
        return -TU_EPERM;
    {
        LockedIrq guard(socket.lock);
        if (socket.closed)
            return -TU_EBADF;
        if (socket.binding || socket.inode || socket.lane)
            return -TU_EINVAL;
        socket.binding = true;
    }
    vfs::Path path;
    const auto result =
        vfs::create_at(user::current_directory(process), address.path, TU_S_IFSOCK | 0777,
                       user::creation_mask(process), nullptr, user::credentials(process), false,
                       process.filesystem->mounts, &path);
    {
        LockedIrq guard(socket.lock);
        socket.binding = false;
        if (!result && !socket.closed) {
            auto& node = *path->node;
            LockedIrq binding_guard(binding_lock(node));
            socket.address = address;
            socket.inode.swap(path);
            node.local_socket = &socket;
        }
    }
    return result == -TU_EEXIST ? -TU_EADDRINUSE : result;
}

long connect(Socket& socket, const Address& address) {
    Peer peer;
    Address bound_peer;
    if (address.family)
        if (auto error = find_peer(address, peer))
            return error;
    if (peer.socket) {
        LockedIrq guard(peer.socket->lock);
        if (peer.socket->type != TU_SOCK_DGRAM)
            return -TU_EPROTOTYPE;
        if (peer.socket->closed || peer.socket->read_shutdown)
            return -TU_ECONNREFUSED;
        if (peer.socket->peer && peer.socket->peer != &socket)
            return -TU_EPERM;
        bound_peer = peer.socket->address;
    }
    Peer retired;
    {
        LockedIrq guard(socket.lock);
        if (socket.closed)
            return -TU_EBADF;
        replace_peer(socket, peer.socket, bound_peer, retired);
    }
    notify_writers(socket);
    socket.events.notify();
    return 0;
}

bool nonblocking(vfs::File& file, unsigned flags) {
    return (flags & TU_MSG_DONTWAIT) ||
           (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK);
}

unsigned inherited_wait(vfs::File& file, unsigned flags) {
    return flags | (nonblocking(file, flags) ? TU_MSG_DONTWAIT : 0);
}

long read(vfs::File& file, vfs::Transfer& transfer, size_t size) {
    if (of(file).type != TU_SOCK_DGRAM) {
        auto* connection = lane(of(file));
        return connection ? ipc::transfer_socket(*connection, transfer, size,
                                                 inherited_wait(file, 0), false)
                          : -TU_ENOTCONN;
    }
    return read_data(file, transfer, size, 0);
}

long write(vfs::File& file, vfs::Transfer& transfer, size_t size) {
    if (of(file).type != TU_SOCK_DGRAM) {
        auto* connection = lane(of(file));
        return connection ? ipc::transfer_socket(*connection, transfer, size,
                                                 inherited_wait(file, 0), true)
                          : -TU_ENOTCONN;
    }
    return send_data(file, transfer, size, 0);
}

unsigned ready(vfs::File& file) {
    auto& socket = of(file);
    if (socket.type != TU_SOCK_DGRAM) {
        vfs::File* connection;
        {
            LockedIrq guard(socket.lock);
            if (socket.closed)
                return TU_POLLHUP;
            if (socket.backlog)
                return socket.pending ? unsigned(TU_POLLIN) : 0u;
            connection = socket.lane;
        }
        return connection ? vfs::ready(*connection) : unsigned(TU_POLLHUP);
    }
    unsigned events = 0;
    Peer peer;
    {
        LockedIrq guard(socket.lock);
        if (socket.head || socket.read_shutdown)
            events |= TU_POLLIN;
        if (socket.closed)
            return events | TU_POLLHUP;
        if (socket.write_shutdown)
            return events | TU_POLLOUT;
        peer.socket = socket.peer;
        if (peer.socket)
            retain(peer.socket);
    }
    if (peer.socket) {
        LockedIrq guard(peer.socket->lock);
        if (peer.socket->closed || peer.socket->read_shutdown ||
            (peer.socket->peer && peer.socket->peer != &socket))
            events |= TU_POLLOUT | TU_POLLERR;
        else if (peer.socket->queued_bytes + peer.socket->reserved_bytes <=
                 peer.socket->receive_bytes - sizeof(Packet))
            events |= TU_POLLOUT;
        else
            peer.socket->credit_waited = true;
    } else {
        // An unconnected socket selects its recipient in the eventual send.
        events |= TU_POLLOUT;
    }
    return events;
}

void stat(vfs::File& file, tunix_stat& out) {
    const auto& socket = *static_cast<Socket*>(file.context);
    out.st_mode = TU_S_IFSOCK | 0600;
    out.st_uid = socket.uid;
    out.st_gid = socket.gid;
    out.st_nlink = 1;
}

const vfs::Operations operations{
    .read = read,
    .write = write,
    .ioctl = nullptr,
    .release = release,
    .ready = ready,
    .source = [](vfs::File& file) { return &static_cast<Socket*>(file.context)->events; },
    .stat = stat,
    .write_empty = true,
    .close_last = close_last};

long make_socket(unsigned type, unsigned flags, const security::Credentials& credentials,
                 vfs::File*& result) {
    if (!ipc::local_socket_accounting.charge(socket_bytes))
        return -TU_ENFILE;
    auto* memory = ipc::funded::allocate(sizeof(Socket), alignof(Socket));
    if (!memory) {
        ipc::local_socket_accounting.uncharge(socket_bytes);
        return -TU_ENOMEM;
    }
    auto* socket = new (memory) Socket{};
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage) {
        put(socket);
        return -TU_ENOMEM;
    }
    result = new (storage) vfs::File{};
    socket->type = type;
    socket->send_bytes = tuning::get(tuning::socket_wmem_default);
    if (socket->type == TU_SOCK_STREAM)
        socket->receive_bytes = tuning::get(tuning::socket_rmem_default);
    socket->uid = credentials.user.effective;
    socket->gid = credentials.group.effective;
    result->operations = &operations;
    result->flags = TU_O_RDWR | (flags & TU_O_NONBLOCK);
    result->context = socket;
    return 0;
}

long connect_stream(vfs::File& file, const Address& address) {
    auto& socket = of(file);
    {
        LockedIrq guard(socket.lock);
        if (socket.lane)
            return -TU_EISCONN;
        if (socket.backlog || socket.binding)
            return -TU_EINVAL;
    }
    Peer hold;
    if (auto error = find_peer(address, hold))
        return error;
    auto& listener = *hold.socket;
    if (listener.type != socket.type)
        return -TU_EPROTOTYPE;
    if (&listener == &socket)
        return -TU_EINVAL;
    const auto creds = user::credentials(caller());
    const tunix_ucred identity{int32_t(caller().pid), creds.user.effective, creds.group.effective};
    auto* first = &socket;
    auto* second = &listener;
    if (reinterpret_cast<uintptr_t>(first) > reinterpret_cast<uintptr_t>(second)) {
        first = &listener;
        second = &socket;
    }
    for (;;) {
        {
            user::InterruptWait waiting(listener.writer);
            const auto outcome = listener.writer.wait(
                [](void* p) {
                    auto& listener = *static_cast<Socket*>(p);
                    LockedIrq guard(listener.lock);
                    return listener.closed || !listener.backlog ||
                           listener.pending_count < listener.backlog;
                },
                &listener, nonblocking(file, 0) ? 0 : UINT64_MAX, true);
            if (outcome != thread::WaitResult::ready)
                return outcome == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
        }
        bool direct;
        {
            LockedIrq guard(listener.lock);
            if (listener.closed || !listener.backlog)
                return -TU_ECONNREFUSED;
            direct = listener.direct;
        }
        vfs::File* ends[2];
        const auto kind =
            socket.type == TU_SOCK_STREAM ? ipc::TransportKind::stream : ipc::TransportKind::packet;
        if (auto error = ipc::create_transport(0, kind, ends, &ipc::local_socket_accounting))
            return error;
        if (direct) {
            // Enrollment is an optimization. A memory shortage must leave
            // the already admitted connection usable through syscalls.
            if (auto* link = ipc::direct::prepare(*ends[0], creds.user.real))
                link->sides[0].owner = {caller().incarnation, caller().image_epoch};
        }
        vfs::File* child = nullptr;
        auto result = make_socket(socket.type, 0, creds, child);
        if (!result) {
            LockedIrq guard(first->lock);
            LockedIrq second_guard(second->lock);
            if (socket.closed)
                result = -TU_EBADF;
            else if (socket.lane)
                result = -TU_EISCONN;
            else if (socket.backlog || socket.binding)
                result = -TU_EINVAL;
            else if (listener.closed || !listener.backlog)
                result = -TU_ECONNREFUSED;
            else if (listener.pending_count >= listener.backlog)
                result = -TU_EAGAIN;
            else {
                auto& accepted = of(*child);
                accepted.accepted = true;
                accepted.passcred = listener.passcred;
                accepted.connecting_image =
                    __atomic_load_n(&caller().image_epoch, __ATOMIC_ACQUIRE);
                accepted.uid = listener.listening_identity.uid;
                accepted.gid = listener.listening_identity.gid;
                accepted.address = listener.address;
                accepted.peer_address = socket.address;
                socket.peer_address = listener.address;
                socket.direct = false; // Only the listener offers this protocol.
                ipc::set_peer(*ends[0], listener.listening_identity);
                ipc::set_peer(*ends[1], identity);
                ipc::set_transport_passcred(*ends[0], socket.passcred);
                ipc::set_transport_passcred(*ends[1], accepted.passcred);
                ipc::set_transport_send_buffer(*ends[0], socket.send_bytes, true);
                ipc::set_transport_send_buffer(*ends[1], accepted.send_bytes, true);
                install_lane(socket, ends[0]);
                install_lane(accepted, ends[1]);
                *listener.pending_tail = child;
                listener.pending_tail = &accepted.pending_next;
                ++listener.pending_count;
                child = nullptr;
            }
        }
        vfs::put(child);
        vfs::put(ends[0]);
        vfs::put(ends[1]);
        if (!result) {
            listener.reader.wake_all();
            listener.events.notify();
            socket.events.notify();
        }
        if (result != -TU_EAGAIN || nonblocking(file, 0))
            return result;
    }
}

struct Pin {
    vfs::File* file = nullptr;

    ~Pin() {
        vfs::put(file);
    }

    long get(int fd, uint64_t rights) {
        if (auto error = vfs::get(*caller().files, fd, rights, file))
            return error;
        return file->operations == &operations ? 0 : -TU_ENOTSOCK;
    }

    Socket& socket() {
        return *static_cast<Socket*>(file->context);
    }
};

bool Buffer::out(void* context, size_t offset, const void* bytes, size_t count) {
    const auto base = static_cast<Buffer*>(context)->address;
    return offset <= UINTPTR_MAX - base &&
           user::copy_to(*caller().space, base + offset, bytes, count);
}

bool Buffer::in(void* context, size_t offset, void* bytes, size_t count) {
    const auto base = static_cast<Buffer*>(context)->address;
    return offset <= UINTPTR_MAX - base &&
           user::copy_from(*caller().space, bytes, base + offset, count);
}
}

using namespace detail;

bool matches(const vfs::File& file) {
    return file.operations == &operations;
}

bool worker_client(const vfs::File& file) {
    if (!matches(file))
        return false;
    const auto& socket = *static_cast<const Socket*>(file.context);
    return __atomic_load_n(&socket.lane, __ATOMIC_ACQUIRE) && socket.type == TU_SOCK_STREAM &&
           !socket.accepted;
}

long create(int type, int protocol) {
    const unsigned flags = unsigned(type) & (TU_O_NONBLOCK | TU_O_CLOEXEC);
    const unsigned kind = unsigned(type) & ~flags;
    if (protocol || (kind != TU_SOCK_DGRAM && kind != TU_SOCK_STREAM && kind != TU_SOCK_SEQPACKET))
        return -TU_EPROTONOSUPPORT;
    vfs::File* file = nullptr;
    if (auto error = make_socket(kind, flags, user::credentials(caller()), file))
        return error;
    const auto result = vfs::install_reference(*caller().files, *file, flags & TU_O_CLOEXEC);
    vfs::put(file);
    return result;
}

long address(int fd, unsigned operation, uintptr_t pointer, uintptr_t length) {
    Pin pin;
    if (auto error = pin.get(fd, TU_RIGHT_SOCKET_CONTROL))
        return error;
    auto& socket = pin.socket();
    Address value;
    if (operation == TU_BIND || operation == TU_CONNECT) {
        if (auto error = decode(*caller().space, pointer, length, value,
                                operation == TU_CONNECT && socket.type == TU_SOCK_DGRAM))
            return error;
        if (operation == TU_BIND)
            return bind(socket, value);
        return socket.type == TU_SOCK_DGRAM ? connect(socket, value)
                                            : connect_stream(*pin.file, value);
    }
    {
        LockedIrq guard(socket.lock);
        if (operation == TU_GETPEERNAME && !socket.peer && !socket.lane)
            return -TU_ENOTCONN;
        value = operation == TU_GETPEERNAME ? socket.peer_address : socket.address;
    }
    uint32_t capacity;
    if (!user::copy_from(*caller().space, &capacity, length, sizeof(capacity)) ||
        !copy_address(value, pointer, capacity) ||
        !user::copy_to(*caller().space, length, &value.length, sizeof(value.length)))
        return -TU_EFAULT;
    return 0;
}

long listen(int fd, int backlog) {
    Pin pin;
    if (auto error = pin.get(fd, TU_RIGHT_SOCKET_CONTROL))
        return error;
    auto& socket = pin.socket();
    if (socket.type == TU_SOCK_DGRAM)
        return -TU_ENOTSUP;
    if (backlog < 0)
        return -TU_EINVAL;
    const auto credentials = user::credentials(caller());
    {
        LockedIrq guard(socket.lock);
        if (!socket.inode || socket.closed || socket.lane)
            return -TU_EINVAL;
        if (!socket.backlog)
            socket.listening_identity = {int32_t(caller().pid), credentials.user.effective,
                                         credentials.group.effective};
        socket.backlog = ipc::listen_backlog(unsigned(backlog));
    }
    socket.writer.wake_all();
    socket.events.notify();
    return 0;
}

long accept(int fd, uintptr_t address, uintptr_t length, unsigned flags) {
    if (flags & ~(TU_O_CLOEXEC | TU_O_NONBLOCK))
        return -TU_EINVAL;
    Pin pin;
    if (auto error = pin.get(fd, TU_RIGHT_SOCKET_CONTROL))
        return error;
    auto& listener = pin.socket();
    if (listener.type == TU_SOCK_DGRAM)
        return -TU_ENOTSUP;

    struct Claim {
        Socket& listener;
        vfs::File* child = nullptr;

        static bool acquire(void* context) {
            auto& claim = *static_cast<Claim*>(context);
            auto& listener = claim.listener;
            LockedIrq guard(listener.lock);
            if (listener.closed || !listener.backlog)
                return true;
            if (!listener.pending || listener.accepting)
                return false;
            listener.accepting = true;
            claim.child = listener.pending;
            return true;
        }
    } claim{listener};

    {
        user::InterruptWait waiting(listener.reader);
        const auto outcome = listener.reader.wait(Claim::acquire, &claim,
                                                  nonblocking(*pin.file, 0) ? 0 : UINT64_MAX, true);
        if (outcome != thread::WaitResult::ready)
            return outcome == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
    }
    if (!claim.child)
        return -TU_EINVAL;

    // The pending head stays owned and exclusively claimed until its address
    // copyout and descriptor publication succeed, including on EMFILE.
    auto& accepted = of(*claim.child);

    struct Output {
        Socket& socket;
        uintptr_t address, length;
        long fd = -TU_EMFILE;
    } out{accepted, address, length};

    // The accepted description remains private until installation. A retry
    // after EMFILE may be completed by another process sharing this listener.
    unsigned side;
    if (auto* link = ipc::direct::pair(*accepted.lane, side))
        link->sides[side].owner = {caller().incarnation, caller().image_epoch};
    claim.child->flags = TU_O_RDWR | (flags & TU_O_NONBLOCK);
    const vfs::Descriptor description{claim.child, TU_RIGHT_ALL};
    const long installed = vfs::install_received(
        *caller().files, &description, 1, flags & TU_O_CLOEXEC,
        [](void* context, const int* descriptors, unsigned count) {
            auto& out = *static_cast<Output*>(context);
            if (!count)
                return false;
            if (out.address) {
                const auto& name = out.socket.peer_address;
                uint32_t capacity;
                if (!user::copy_from(*caller().space, &capacity, out.length, sizeof(capacity)) ||
                    !copy_address(name, out.address, capacity) ||
                    !user::copy_to(*caller().space, out.length, &name.length,
                                   sizeof(name.length))) {
                    out.fd = -TU_EFAULT;
                    return false;
                }
            }
            out.fd = descriptors[0];
            return true;
        },
        &out);
    {
        LockedIrq guard(listener.lock);
        if (installed == 1) {
            listener.pending = accepted.pending_next;
            if (!listener.pending)
                listener.pending_tail = &listener.pending;
            --listener.pending_count;
        }
        listener.accepting = false;
    }
    if (installed == 1) {
        vfs::put(claim.child);
        listener.writer.wake_all();
    }
    listener.reader.wake_all();
    return installed < 0 && installed != -TU_EFAULT ? installed : out.fd;
}

long option(int fd, int level, int option, uintptr_t value, uintptr_t length, bool set) {
    Pin pin;
    if (auto error = pin.get(fd, TU_RIGHT_SOCKET_CONTROL))
        return error;
    if (level != TU_SOL_SOCKET)
        return -TU_ENOPROTOOPT;
    auto& socket = pin.socket();
    auto& space = *caller().space;
    int state;
    if (set) {
        if (option == TU_SO_DIRECT_IO) {
            if (socket.type != TU_SOCK_STREAM)
                return -TU_ENOPROTOOPT;
            if (length != sizeof(state))
                return -TU_EINVAL;
            if (!user::copy_from(space, &state, value, sizeof(state)))
                return -TU_EFAULT;
            LockedIrq guard(socket.lock);
            if ((state != 0 && state != 1) || socket.lane || socket.backlog)
                return -TU_EINVAL;
            socket.direct = state;
            return 0;
        }
        if (option == TU_SO_SNDBUF) {
            if (length < sizeof(state))
                return -TU_EINVAL;
            if (!user::copy_from(space, &state, value, sizeof(state)))
                return -TU_EFAULT;
            const auto bytes = ipc::socket_send_buffer(state);
            vfs::File* connection;
            {
                LockedIrq guard(socket.lock);
                connection = socket.lane;
                if (!connection)
                    socket.send_bytes = bytes;
            }
            if (connection)
                ipc::set_transport_send_buffer(*connection, bytes);
            return 0;
        }
        if (option == TU_SO_RCVBUF && socket.type == TU_SOCK_STREAM) {
            // Linux unix(7): SO_RCVBUF is a local advisory value for
            // streams. The sender's SO_SNDBUF governs actual backpressure.
            if (length < sizeof(state))
                return -TU_EINVAL;
            if (!user::copy_from(space, &state, value, sizeof(state)))
                return -TU_EFAULT;
            LockedIrq guard(socket.lock);
            socket.receive_bytes = ipc::socket_receive_buffer(state);
            return 0;
        }
        if (option != TU_SO_PASSCRED && !(socket.type == TU_SOCK_DGRAM && option == TU_SO_RCVBUF))
            return -TU_ENOPROTOOPT;
        if (length != sizeof(state))
            return -TU_EINVAL;
        if (!user::copy_from(space, &state, value, sizeof(state)))
            return -TU_EFAULT;
        if (option == TU_SO_RCVBUF &&
            (state < int(sizeof(Packet)) || size_t(state) > ipc::SocketMemoryBudget::limit()))
            return -TU_EINVAL;
        {
            LockedIrq guard(socket.lock);
            if (option == TU_SO_PASSCRED) {
                socket.passcred = state != 0;
                if (socket.lane)
                    ipc::set_transport_passcred(*socket.lane, socket.passcred);
            } else
                socket.receive_bytes = unsigned(state);
        }
        if (option == TU_SO_RCVBUF)
            notify_writers(socket);
        return 0;
    }
    if (option == TU_SO_STREAM_INFO && socket.type == TU_SOCK_STREAM) {
        auto* connection = lane(socket);
        if (!connection)
            return -TU_ENOTCONN;
        tunix_unix_stream_info info{};
        ipc::direct::inspect(*connection, info);
        uint32_t bytes;
        if (!user::copy_from(space, &bytes, length, sizeof(bytes)))
            return -TU_EFAULT;
        if (bytes > sizeof(info))
            bytes = sizeof(info);
        return (!bytes || user::copy_to(space, value, &info, bytes)) &&
                       user::copy_to(space, length, &bytes, sizeof(bytes))
                   ? 0
                   : -TU_EFAULT;
    }
    if (option == TU_SO_PEERCRED && socket.type != TU_SOCK_DGRAM) {
        auto* connection = lane(socket);
        if (!connection)
            return -TU_ENOTCONN;
        const auto& identity = ipc::transport_peer(*connection);
        uint32_t capacity;
        if (!user::copy_from(space, &capacity, length, sizeof(capacity)))
            return -TU_EFAULT;
        const uint32_t size = capacity < sizeof(identity) ? capacity : sizeof(identity);
        return (!size || user::copy_to(space, value, &identity, size)) &&
                       user::copy_to(space, length, &size, sizeof(size))
                   ? 0
                   : -TU_EFAULT;
    }
    {
        LockedIrq guard(socket.lock);
        switch (option) {
        case TU_SO_DIRECT_IO:
            if (socket.type != TU_SOCK_STREAM)
                return -TU_ENOPROTOOPT;
            state = socket.direct;
            break;
        case TU_SO_SNDBUF:
            state = socket.lane ? ipc::transport_send_buffer(*socket.lane) : socket.send_bytes;
            break;
        case TU_SO_RCVBUF:
            if (socket.type != TU_SOCK_DGRAM && socket.type != TU_SOCK_STREAM)
                return -TU_ENOPROTOOPT;
            state = int(socket.receive_bytes);
            break;
        case TU_SO_PASSCRED:
            state = socket.passcred;
            break;
        case TU_SO_TYPE:
            state = int(socket.type);
            break;
        case TU_SO_ACCEPTCONN:
            state = socket.backlog != 0;
            break;
        case TU_SO_ERROR:
            state = 0;
            break;
        default:
            return -TU_ENOPROTOOPT;
        }
    }
    uint32_t size;
    if (!user::copy_from(space, &size, length, sizeof(size)))
        return -TU_EFAULT;
    if (size > sizeof(state))
        size = sizeof(state);
    return (!size || user::copy_to(space, value, &state, size)) &&
                   user::copy_to(space, length, &size, sizeof(size))
               ? 0
               : -TU_EFAULT;
}

long stream_peer(int fd, tunix_login_peer& peer, uint64_t& image) {
    Pin pin;
    if (auto error = pin.get(fd, TU_RIGHT_SOCKET_CONTROL))
        return error;
    auto& socket = pin.socket();
    if (!socket.accepted || socket.type != TU_SOCK_STREAM)
        return -TU_EPERM;
    peer = ipc::transport_login_peer(*socket.lane);
    image = socket.connecting_image;
    return 0;
}

vfs::File* pin_login_connection(int fd, tunix_login_peer& peer) {
    Pin pin;
    if (pin.get(fd, TU_RIGHT_SOCKET_CONTROL))
        return nullptr;
    auto& socket = pin.socket();
    if (!socket.accepted || socket.type != TU_SOCK_SEQPACKET)
        return nullptr;
    // The connected lane and its peer snapshot are immutable after accept.
    // A pinned description retains both even if the connecting PID exits.
    peer = ipc::transport_login_peer(*socket.lane);
    __atomic_add_fetch(&socket.lane->references, 1u, __ATOMIC_RELAXED);
    return socket.lane;
}

long shutdown(int fd, int how) {
    Pin pin;
    if (auto error = pin.get(fd, TU_RIGHT_SOCKET_CONTROL))
        return error;
    if (how < 0 || how > 2)
        return -TU_EINVAL;
    auto& socket = pin.socket();
    if (socket.type != TU_SOCK_DGRAM) {
        auto* connection = lane(socket);
        if (!connection)
            return -TU_ENOTCONN;
        ipc::shutdown_socket(*connection, how, true);
        return 0;
    }
    Packet* packets = nullptr;
    {
        LockedIrq guard(socket.lock);
        if (!socket.peer)
            return -TU_ENOTCONN;
        if (how != 1) {
            socket.read_shutdown = true;
            packets = detach_input(socket);
        }
        if (how != 0)
            socket.write_shutdown = true;
    }
    socket.reader.wake_all();
    notify_writers(socket);
    socket.events.notify();
    discard(packets);
    return 0;
}

long buffer(int fd, uintptr_t data, size_t size, unsigned flags, bool send, uintptr_t peer,
            uintptr_t peer_length) {
    Pin pin;
    const unsigned allowed =
        TU_MSG_DONTWAIT | (send ? TU_MSG_NOSIGNAL : TU_MSG_PEEK | TU_MSG_TRUNC);
    if (flags & ~allowed)
        return -TU_ENOTSUP;
    if (auto error = pin.get(fd, send ? TU_RIGHT_WRITE : TU_RIGHT_READ))
        return error;
    Buffer user_buffer{data};
    vfs::Transfer transfer{&user_buffer, Buffer::out, Buffer::in};
    if (pin.socket().type != TU_SOCK_DGRAM) {
        if (send && peer)
            return -TU_EISCONN;
        auto* connection = lane(pin.socket());
        if (!connection)
            return -TU_ENOTCONN;
        if (!send && peer) {
            const uint32_t unnamed = 0;
            if (!user::copy_to(*caller().space, peer_length, &unnamed, sizeof(unnamed)))
                return -TU_EFAULT;
        }
        return ipc::transfer_socket(*connection, transfer, size, inherited_wait(*pin.file, flags),
                                    send);
    }
    if (send) {
        Address destination;
        if (peer)
            if (auto error = decode(*caller().space, peer, peer_length, destination))
                return error;
        return send_data(*pin.file, transfer, size, flags, peer ? &destination : nullptr);
    }

    struct Output {
        vfs::Transfer& transfer;
        uintptr_t peer, length;
        uint32_t capacity = 0;
    } output{transfer, peer, peer_length};

    if (peer &&
        !user::copy_from(*caller().space, &output.capacity, peer_length, sizeof(output.capacity)))
        return -TU_EFAULT;
    return read_data(*pin.file, transfer, size, flags,
                     {&output, [](void* context, Packet& packet, size_t count, bool) -> long {
                          auto& out = *static_cast<Output*>(context);
                          if (out.peer && (!copy_address(packet.source, out.peer, out.capacity) ||
                                           !user::copy_to(*caller().space, out.length,
                                                          &packet.source.length, sizeof(uint32_t))))
                              return -TU_EFAULT;
                          return !count || out.transfer.out(out.transfer.context, 0,
                                                            packet.payload(), count)
                                     ? 0
                                     : -TU_EFAULT;
                      }});
}

long message(int fd, uintptr_t address, unsigned flags, bool send) {
    const unsigned allowed =
        TU_MSG_DONTWAIT |
        (send ? TU_MSG_NOSIGNAL : TU_MSG_PEEK | TU_MSG_TRUNC | TU_MSG_CMSG_CLOEXEC);
    if (flags & ~allowed)
        return -TU_ENOTSUP;
    vfs::Descriptor description;
    if (auto error = vfs::pin_description(*caller().files, fd,
                                          send ? TU_RIGHT_WRITE : TU_RIGHT_READ, description))
        return error;
    Pin pin{description.file};
    if (!matches(*pin.file))
        return -TU_ENOTSOCK;
    if (pin.socket().type != TU_SOCK_DGRAM) {
        auto* connection = lane(pin.socket());
        return connection
                   ? ipc::message_socket(*connection, address, inherited_wait(*pin.file, flags),
                                         send, description.rights)
                   : -TU_ENOTCONN;
    }
    return datagram_message(*pin.file, address, flags, send, description.rights);
}
}

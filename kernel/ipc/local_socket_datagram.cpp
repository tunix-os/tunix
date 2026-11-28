#include "local_socket_internal.hpp"

#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/user_iovecs.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::local_socket::detail {
size_t Packet::queued_charge() const {
    return allocation() + (rights ? rights->allocation() : 0);
}

namespace {
long send_with_rights(vfs::File& file, vfs::Transfer& transfer, size_t bytes, unsigned flags,
                      const Address* address, ipc::SocketRights*& rights) {
    const size_t metadata = sizeof(Packet) + (rights ? rights->allocation() : 0);
    if (bytes > INT64_MAX || bytes > SIZE_MAX - metadata)
        return -TU_EMSGSIZE;
    auto& socket = *static_cast<Socket*>(file.context);
    Peer destination;
    Address source;
    bool broken;
    unsigned send_bytes;
    {
        LockedIrq guard(socket.lock);
        broken = socket.closed || socket.write_shutdown;
        send_bytes = socket.send_bytes;
        source = socket.address;
        if (!socket.inode)
            source.length = 0;
        if (!broken && !address && socket.peer) {
            destination.socket = socket.peer;
            retain(destination.socket);
        }
    }
    if (broken) {
        auto& task = *user::current_task();
        if (!(flags & TU_MSG_NOSIGNAL))
            user::signal_send(task.process->pid, TU_SIGPIPE, task.tid);
        return -TU_EPIPE;
    }
    if (bytes > send_bytes - 32)
        return -TU_EMSGSIZE;
    if (address)
        if (auto error = find_peer(*address, destination))
            return error;
    if (!destination.socket)
        return -TU_EDESTADDRREQ;

    auto& peer = *destination.socket;
    if (peer.type != TU_SOCK_DGRAM)
        return -TU_EPROTOTYPE;
    const size_t allocation = sizeof(Packet) + bytes;
    const size_t reserved = metadata + bytes;
    struct Admission {
        Socket& peer;
        const Socket& sender;
        size_t bytes;
        long result = -TU_EAGAIN;

        static bool admit(void* pointer) {
            auto& state = *static_cast<Admission*>(pointer);
            auto& peer = state.peer;
            LockedIrq guard(peer.lock);
            if (peer.closed || peer.read_shutdown)
                state.result = -TU_ECONNREFUSED;
            else if (peer.peer && peer.peer != &state.sender)
                state.result = -TU_EPERM;
            else if (state.bytes > peer.receive_bytes)
                state.result = -TU_EMSGSIZE;
            else if (peer.queued_bytes + peer.reserved_bytes <= peer.receive_bytes - state.bytes) {
                peer.reserved_bytes += state.bytes;
                state.result = 0;
            } else
                peer.credit_waited = true;
            return state.result != -TU_EAGAIN;
        }
    } admission{peer, socket, reserved};
    if (!Admission::admit(&admission) && !nonblocking(file, flags)) {
        user::InterruptWait waiting(peer.writer);
        const auto outcome = peer.writer.wait(Admission::admit, &admission, UINT64_MAX, true);
        if (outcome == thread::WaitResult::interrupted)
            return -TU_EINTR;
    }
    if (admission.result)
        return admission.result;

    // Reserve both recipient credit and system memory before allocation/copy.
    // An admission that faults or loses the peer returns both exactly once.
    long result = -TU_ENOBUFS;
    Packet* packet = nullptr;
    if (ipc::local_socket_accounting.charge(allocation)) {
        if (auto* memory = memory::allocate(allocation, alignof(Packet))) {
            const auto credentials = user::credentials(caller());
            packet = new (memory) Packet{nullptr, bytes, source,
                                          {int32_t(caller().pid), credentials.user.real,
                                           credentials.group.real}};
            if (bytes && !transfer.in(transfer.context, 0, packet->payload(), bytes)) {
                result = -TU_EFAULT;
            } else {
                LockedIrq guard(peer.lock);
                if (peer.closed || peer.read_shutdown)
                    result = -TU_ECONNREFUSED;
                else if (peer.peer && peer.peer != &socket)
                    result = -TU_EPERM;
                else {
                    packet->rights = rights;
                    rights = nullptr;
                    if (peer.tail)
                        peer.tail->next = packet;
                    else
                        peer.head = packet;
                    peer.tail = packet;
                    peer.reserved_bytes -= reserved;
                    peer.queued_bytes += reserved;
                    packet = nullptr;
                    result = long(bytes);
                }
            }
        } else {
            ipc::local_socket_accounting.uncharge(allocation);
            result = -TU_ENOMEM;
        }
    }
    if (result < 0) {
        {
            LockedIrq guard(peer.lock);
            peer.reserved_bytes -= reserved;
        }
        discard(packet);
        notify_writers(peer);
    } else {
        peer.reader.wake_all();
        peer.events.notify();
    }
    return result;
}

}

long send_data(vfs::File& file, vfs::Transfer& transfer, size_t bytes, unsigned flags,
               const Address* address) {
    ipc::SocketRights* rights = nullptr;
    return send_with_rights(file, transfer, bytes, flags, address, rights);
}

long read_data(vfs::File& file, vfs::Transfer& transfer, size_t size, unsigned flags,
               Delivery delivery) {
    auto& socket = *static_cast<Socket*>(file.context);
    struct Claim {
        Socket& socket;
        Packet* packet = nullptr;
        bool credentials = false, eof = false;

        static bool acquire(void* pointer) {
            auto& claim = *static_cast<Claim*>(pointer);
            auto& socket = claim.socket;
            LockedIrq guard(socket.lock);
            claim.eof = socket.read_shutdown || socket.closed;
            if (claim.eof || !socket.head || socket.reader_busy)
                return claim.eof;
            socket.reader_busy = true;
            claim.packet = socket.head;
            claim.credentials = socket.passcred;
            return true;
        }
    } claim{socket};
    if (!Claim::acquire(&claim)) {
        if (nonblocking(file, flags))
            return -TU_EAGAIN;
        user::InterruptWait waiting(socket.reader);
        const auto outcome = socket.reader.wait(Claim::acquire, &claim, UINT64_MAX, true);
        if (outcome != thread::WaitResult::ready)
            return outcome == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
    }
    if (claim.eof) {
        Packet end{};
        end.source.length = 0;
        return delivery.out ? delivery.out(delivery.context, end, 0, false) : 0;
    }

    auto& packet = *claim.packet;
    const size_t count = size < packet.bytes ? size : packet.bytes;
    const size_t returned = flags & TU_MSG_TRUNC ? packet.bytes : count;
    const long result = delivery.out
                            ? delivery.out(delivery.context, packet, count, claim.credentials)
                            : (!count || transfer.out(transfer.context, 0, packet.payload(), count))
                                  ? 0 : -TU_EFAULT;
    const bool consume = result >= 0 && !(flags & TU_MSG_PEEK);
    Packet* abandoned = nullptr;
    bool signal_credit = false;
    {
        LockedIrq guard(socket.lock);
        if (consume) {
            socket.head = packet.next;
            if (!socket.head)
                socket.tail = nullptr;
            packet.next = nullptr;
            socket.queued_bytes -= packet.queued_charge();
        }
        socket.reader_busy = false;
        if (socket.closed || socket.read_shutdown)
            abandoned = detach_input(socket);
        if ((consume || abandoned) && socket.credit_waited) {
            signal_credit = true;
            socket.credit_waited = false;
        }
    }
    if (consume)
        discard(&packet);
    discard(abandoned);
    if (signal_credit)
        notify_writers(socket);
    socket.reader.wake_all();
    return result < 0 ? result : long(returned);
}

namespace {
struct Message {
    uintptr_t address;
    tunix_msghdr header{};
    user::IoVectors vectors;
    unsigned flags;

    bool copy(size_t offset, void* bytes, size_t size, bool to_user) {
        auto* buffer = static_cast<uint8_t*>(bytes);
        for (unsigned i = 0; i < header.iovlen && size; ++i) {
            const auto& iov = vectors[i];
            if (offset >= iov.length) {
                offset -= iov.length;
                continue;
            }
            const size_t room = iov.length - offset;
            const size_t part = room < size ? room : size;
            Buffer segment{iov.base};
            if (to_user ? !Buffer::out(&segment, offset, buffer, part)
                        : !Buffer::in(&segment, offset, buffer, part))
                return false;
            buffer += part;
            size -= part;
            offset = 0;
        }
        return !size;
    }
};

long deliver_message(void* context, Packet& packet, size_t count, bool credentials) {
    auto& msg = *static_cast<Message*>(context);
    constexpr size_t cred_size = sizeof(tunix_cmsghdr) + sizeof(tunix_ucred);
    constexpr size_t cred_space = (cred_size + 7) & ~size_t(7);
    const size_t capacity = msg.header.controllen;
    const bool include_cred = credentials && capacity >= cred_size;
    const size_t offset = include_cred ? cred_space : 0;
    const size_t room = capacity >= offset + sizeof(tunix_cmsghdr)
                            ? (capacity - offset - sizeof(tunix_cmsghdr)) / sizeof(int) : 0;
    const unsigned offered = packet.rights ? packet.rights->count : 0;
    const unsigned wanted = room < offered ? unsigned(room) : offered;
    struct Output {
        Message& msg;
        Packet& packet;
        size_t count;
        unsigned offered;
        bool credentials, include_cred;
    } output{msg, packet, count, offered, credentials, include_cred};
    return vfs::install_received(
        *caller().files, packet.rights ? packet.rights->descriptors() : nullptr, wanted, msg.flags & TU_MSG_CMSG_CLOEXEC,
        [](void* context, const int* fds, unsigned count) {
            auto& out = *static_cast<Output*>(context);
            auto& message = out.msg;
            auto& packet = out.packet;
            auto header = message.header;
            header.flags = out.count < packet.bytes ? TU_MSG_TRUNC : 0;
            if (count < out.offered || (out.credentials && !out.include_cred))
                header.flags |= TU_MSG_CTRUNC;
            header.controllen = 0;
            auto& space = *caller().space;
            if (out.include_cred &&
                !ipc::copy_socket_control(space, header, message.header.controllen,
                                          TU_SCM_CREDENTIALS, &packet.sender, sizeof(packet.sender)))
                return false;
            if (count &&
                !ipc::copy_socket_control(space, header, message.header.controllen,
                                          TU_SCM_RIGHTS, fds, count * sizeof(int)))
                return false;
            if (header.name && !copy_address(packet.source, header.name, header.namelen))
                return false;
            header.namelen = header.name ? packet.source.length : 0;
            return message.copy(0, packet.payload(), out.count, true) &&
                   user::copy_to(*caller().space, message.address, &header, sizeof(header));
        }, &output);
}
}

long datagram_message(vfs::File& file, uintptr_t address, unsigned flags, bool send,
                      uint64_t rights) {
    Message msg{.address = address, .vectors = {}, .flags = flags};
    auto& space = *caller().space;
    if (!user::copy_from(space, &msg.header, address, sizeof(msg.header)))
        return -TU_EFAULT;
    if (msg.header.iovlen > TU_IOV_MAX)
        return -TU_EMSGSIZE;
    if (msg.header.controllen && !(rights & TU_RIGHT_TRANSFER))
        return -TU_EPERM;
    if (auto error = msg.vectors.snapshot(space, msg.header.iov, msg.header.iovlen))
        return error;
    size_t size = 0;
    for (unsigned i = 0; i < msg.header.iovlen; ++i) {
        if (msg.vectors[i].length > INT64_MAX - size)
            return -TU_EMSGSIZE;
        size += msg.vectors[i].length;
    }
    vfs::Transfer transfer{&msg, nullptr,
                           [](void* p, size_t offset, void* data, size_t size) {
                               return static_cast<Message*>(p)->copy(offset, data, size, false);
                           }};
    if (!send)
        return read_data(file, transfer, size, flags, {&msg, deliver_message});

    Address destination;
    if (msg.header.name)
        if (auto error = decode(space, msg.header.name, msg.header.namelen, destination))
            return error;
    ipc::SocketRights* attached = nullptr;
    if (auto error = ipc::collect_socket_rights(caller(), msg.header.control, msg.header.controllen,
                                              attached))
        return error;
    const auto result = send_with_rights(file, transfer, size, flags,
                                         msg.header.name ? &destination : nullptr, attached);
    ipc::release_socket_rights(attached);
    return result;
}
}

#include "local_socket_internal.hpp"

#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/user_iovecs.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::local_socket::detail {
namespace {
constexpr size_t control_bytes = 64;
struct Rights {
    unsigned count = 0;
    vfs::Descriptor descriptors[vfs::max_transfer_descriptors]{};

    ~Rights() {
        for (unsigned i = 0; i < count; ++i)
            vfs::drop_transfer(descriptors[i]);
    }
};

long send_with_rights(vfs::File& file, vfs::Transfer& transfer, size_t bytes, unsigned flags,
               const Address* address, Rights* rights) {
    if (bytes > INT64_MAX || bytes > SIZE_MAX - sizeof(Packet))
        return -TU_EMSGSIZE;
    auto& socket = *static_cast<Socket*>(file.context);
    Peer destination;
    Address source;
    bool broken;
    {
        LockedIrq guard(socket.lock);
        broken = socket.closed || socket.write_shutdown;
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
    if (address)
        if (auto error = find_peer(*address, destination))
            return error;
    if (!destination.socket)
        return -TU_EDESTADDRREQ;

    auto& peer = *destination.socket;
    if (peer.type != TU_SOCK_DGRAM)
        return -TU_EPROTOTYPE;
    const size_t reserved = sizeof(Packet) + bytes;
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
    if (charge(reserved)) {
        if (auto* memory = memory::allocate(reserved, alignof(Packet))) {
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
                    if (rights) {
                        packet->descriptors = rights->count;
                        for (unsigned i = 0; i < rights->count; ++i)
                            packet->rights[i] = rights->descriptors[i];
                        rights->count = 0;
                    }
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
            uncharge(reserved);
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
    return send_with_rights(file, transfer, bytes, flags, address, nullptr);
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
            socket.queued_bytes -= sizeof(Packet) + packet.bytes;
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
    unsigned char control[control_bytes]{};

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

    bool control_item(unsigned offset, unsigned type, const void* payload, unsigned bytes) {
        const tunix_cmsghdr name{sizeof(tunix_cmsghdr) + bytes, TU_SOL_SOCKET, int32_t(type)};
        if (offset + name.length > sizeof(control))
            return false;
        x86::copy_ram(control + offset, &name, sizeof(name));
        x86::copy_ram(control + offset + sizeof(name), payload, bytes);
        return true;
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
    const unsigned wanted = room < packet.descriptors ? unsigned(room) : packet.descriptors;
    struct Output {
        Message& msg;
        Packet& packet;
        size_t count, offset;
        bool credentials, include_cred;
    } output{msg, packet, count, offset, credentials, include_cred};
    return vfs::install_received(
        *caller().files, packet.rights, wanted, msg.flags & TU_MSG_CMSG_CLOEXEC,
        [](void* context, const int* fds, unsigned count) {
            auto& out = *static_cast<Output*>(context);
            auto& message = out.msg;
            auto& packet = out.packet;
            auto header = message.header;
            header.flags = out.count < packet.bytes ? TU_MSG_TRUNC : 0;
            if (count < packet.descriptors || (out.credentials && !out.include_cred))
                header.flags |= TU_MSG_CTRUNC;
            header.controllen = 0;
            if (out.include_cred) {
                if (!message.control_item(0, TU_SCM_CREDENTIALS, &packet.sender, sizeof(packet.sender)))
                    return false;
                header.controllen = cred_size;
            }
            if (count) {
                const size_t size = sizeof(int) * count;
                if (!message.control_item(unsigned(out.offset), TU_SCM_RIGHTS, fds, unsigned(size)))
                    return false;
                header.controllen = out.offset + sizeof(tunix_cmsghdr) + size;
            }
            if (header.controllen) {
                const auto aligned = (header.controllen + 7) & ~uint64_t(7);
                if (aligned <= message.header.controllen)
                    header.controllen = aligned;
            }
            if (header.name && !copy_address(packet.source, header.name, header.namelen))
                return false;
            header.namelen = header.name ? packet.source.length : 0;
            return message.copy(0, packet.payload(), out.count, true) &&
                   (!header.controllen || user::copy_to(*caller().space, header.control,
                                                         message.control, header.controllen)) &&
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
    Rights attached;
    if (auto error = ipc::collect_socket_rights(caller(), msg.header.control, msg.header.controllen,
                                                attached.descriptors, attached.count))
        return error;
    return send_with_rights(file, transfer, size, flags, msg.header.name ? &destination : nullptr, &attached);
}
}

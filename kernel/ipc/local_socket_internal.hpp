// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs.hpp>

namespace kernel::user {
struct Process;
struct Space;
}

namespace kernel::ipc {
struct SocketRights;
}

namespace kernel::local_socket {
namespace detail {
constexpr unsigned default_receive_bytes = 256 * 1024;

// A full sun_path without NUL can be supplied on input. Keep space for the
// terminator when returning the canonical, possibly truncated address.
struct Address {
    uint16_t family = TU_AF_UNIX;
    char path[TU_UNIX_PATH_MAX + 1]{};
    uint32_t length = sizeof(family);
};

static_assert(offsetof(Address, path) == sizeof(uint16_t));

struct Packet {
    Packet* next = nullptr;
    size_t bytes;
    Address source;
    tunix_ucred sender;
    ipc::SocketRights* rights = nullptr;

    size_t allocation() const {
        return sizeof(*this) + bytes;
    }

    size_t queued_charge() const;

    void* payload() {
        return this + 1;
    }
};

}

struct Socket {
    unsigned refs = 1;
    SpinLock lock;
    bool closed = false, binding = false, reader_busy = false;
    bool read_shutdown = false, write_shutdown = false, passcred = false;
    bool credit_waited = false;
    unsigned receive_bytes = detail::default_receive_bytes;
    unsigned send_bytes = 0; ///< Outbound policy before a connected lane is published.
    unsigned type;
    uint32_t uid, gid;
    size_t queued_bytes = 0, reserved_bytes = 0;
    detail::Packet* head = nullptr;
    detail::Packet* tail = nullptr;
    vfs::Path inode;
    detail::Address address, peer_address;
    Socket* peer = nullptr; ///< Retained until disconnect or last descriptor close.
    ipc::PollSource events;
    thread::WaitQueue reader, writer;

    // Stream/packet listener and connection state. The public description
    // owns its hidden connection file from publication until final release.
    unsigned backlog = 0, pending_count = 0;
    bool accepting = false, accepted = false, direct = false;
    uint64_t connecting_image = 0; // Immutable on an accepted connection.
    tunix_ucred listening_identity{};
    vfs::File* lane = nullptr;
    ipc::PollLink relay;
    vfs::File* pending = nullptr;
    vfs::File** pending_tail = &pending;
    vfs::File* pending_next = nullptr;

    // Incoming connected sockets subscribe to write-readiness changes. Link
    // changes take own state -> peer observers. Notification takes observers
    // -> PollSource, without accessing an observer's state.
    SpinLock observer_lock;
    Socket* observers = nullptr;
    Socket** observer_prev = nullptr;
    Socket* observer_next = nullptr;
};

namespace detail {
struct Peer {
    Socket* socket = nullptr;
    ~Peer();
};

struct Buffer {
    uintptr_t address;

    static bool out(void*, size_t, const void*, size_t);
    static bool in(void*, size_t, void*, size_t);
};

struct Delivery {
    void* context;
    long (*out)(void*, Packet&, size_t bytes, bool passcred);
};

user::Process& caller();
void retain(Socket*);
void discard(Packet*);
Packet* detach_input(Socket&);
void notify_writers(Socket&);
bool nonblocking(vfs::File&, unsigned);
long decode(user::Space&, uintptr_t, size_t, Address&, bool disconnect = false);
bool copy_address(const Address&, uintptr_t, uint32_t capacity);
long find_peer(const Address&, Peer&);
long send_data(vfs::File&, vfs::Transfer&, size_t, unsigned, const Address* = nullptr);
long read_data(vfs::File&, vfs::Transfer&, size_t, unsigned, Delivery = {});
long datagram_message(vfs::File&, uintptr_t, unsigned flags, bool send, uint64_t rights);
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/workload_resources.hpp>
#include <kernel/ipc.hpp>
#include <kernel/object_index.hpp>
#include <tunix/internal/unix_direct.hpp>
#include <tunix/service_io.h>
#include <tunix/socket_options.h>

namespace kernel::user {
struct SharedCharge;
}

namespace kernel::ipc::direct {
namespace wire = tunix::local;
struct Pair;
struct Binding;

/// A pathname connection names its connecting and accepting images.
/// An anonymous stream selects each owner on first exclusive enrollment.
/// Other FD owners can use ordinary syscalls on the same stream.
struct Owner {
    uint64_t process, image;
};

/** Frames are owned by a single stream. The sender and receiver map the
 * same pages RW and RO respectively. No user-supplied physical address. */
struct Pages {
    uint64_t* frames{};
    unsigned count{};
    user::SharedCharge* owner{};
    user::workload::Controller* payer{};

    bool prepare(uint32_t uid, unsigned pages);
    void release();
    void* at(size_t offset = 0) const;
    /// Activate a protected direct mapping. Owner retires it before releasing the pages.
    uintptr_t map(user::Space&, void* owner, bool writable) const;
};

/// Kernel readers own an immutable extent layout until commit or abort.
/// Bytes are peer supplied and must be copied before being interpreted.
struct Slice {
    const Pages* extents{};
    uint64_t position{}, capacity{};
    bool copy(vfs::Transfer&, unsigned count) const;
};

/** One direction of an opted-in transport. Except for interest counters,
 * transitions and snapshots below require the existing queue lock. */
struct Lane {
    SpinLock* lock{};
    thread::WaitQueue *readable{}, *writable{};
    unsigned *used{}, *limit{};
    wire::Cursor *sender{}, *receiver{};
    wire::Interest *source{}, *destination{};
    Pages payload[wire::extents];
    uint64_t capacity{}, cut{};
    bool sealed = true, closed = false;
    bool borrowed = false;    ///< Kernel copy outside the queue lock pins the extent layout.
    bool credentials = false; ///< Receiver requires a kernel stamp on each send.

    /// Snapshot and validate the direct prefix before the mediated tail.
    unsigned available() const;
    unsigned reserve(Slice&);
    void commit(const Slice&, unsigned count);
    void seal();
    void resume();
    void shutdown();
};

struct Pair {
    struct Side {
        Owner owner{};
        Pages progress;
        Binding* binding{};
    } sides[2];

    thread::Mutex lifecycle; ///< Sleepable setup/teardown, never taken for payload or wakeup.
    Pages notification;
    Lane lanes[2];
    PollSource* events{};
    PollSource* peer_events{}; ///< Separate directional interest for socketpair peers.
    bool retired{};
    uint32_t uid{};

    static Pair* create(uint32_t uid, PollSource& events);
    void destroy();

    wire::Signals& signals() const {
        return *static_cast<wire::Signals*>(notification.at());
    }

    /// A userspace publication can affect the other endpoint only. Caller
    /// holds a transport reference and derives side from an enrolled binding.
    void kick(unsigned side) const;
    /// Lifecycle changes can affect both directions, including legacy sleepers.
    void notify() const;
};

/// Register before checking a blocking predicate. The producer's publication
/// CAS and this increment form the store/load barrier against a lost wakeup.
struct Interest {
    uint32_t* counter{};

    explicit Interest(uint32_t* slot) : counter(slot) {
        if (counter)
            __atomic_add_fetch(counter, 1u, __ATOMIC_SEQ_CST);
    }

    ~Interest() {
        if (counter)
            __atomic_sub_fetch(counter, 1u, __ATOMIC_RELEASE);
    }
};

/// Thread context on a refused wired-page reservation. Return true if idle
/// capacity owned by this UID was freed. Never wait on another pair's lifecycle.
bool recover_window_pages(uint32_t uid, unsigned pages);

// Private transport hooks. Only a pinned ordinary stream socket is eligible.
/// Does the open description represent an anonymous SOCK_STREAM socketpair?
bool anonymous(const vfs::File&);
/// Install the optional shared stream on first demand. Thread context, pinned
/// endpoint. Failure leaves both directions usable via ordinary syscalls.
Pair* offer(vfs::File&, unsigned& side);
Pair* prepare(vfs::File& transport, uint32_t uid);
Pair* pair(vfs::File& transport, unsigned& side);
void inspect(vfs::File& transport, tunix_unix_stream_info& info);
/// Publish a local socket's current open-description status after F_SETFL.
void publish_flags(vfs::File& socket);

// Process and descriptor transitions enter from the shared binding registry.
long control(user::Process&, unsigned operation, const tunix_service_binding&, uintptr_t output);
void retire(user::Process&);
void retire(vfs::Files&, int descriptor);
} // namespace kernel::ipc::direct

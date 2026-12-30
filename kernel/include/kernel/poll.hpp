// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/wait.hpp>

namespace kernel::ipc {
class PollSource;

struct PollWait {
    bool pending = false;
    thread::WaitQueue queue;

    void notify(thread::WakePlacement placement = thread::WakePlacement::ordinary) {
        if (!__atomic_exchange_n(&pending, true, __ATOMIC_RELEASE))
            queue.wake_one(placement);
    }
};

struct PollLink {
    PollWait* waiter = nullptr;
    PollLink* next = nullptr;
    PollLink** previous = nullptr;
    PollSource* source = nullptr;
    // Trusted wrapper links only. Their target is a leaf under this source.
    PollSource* relay = nullptr;
    /// Optional persistent observer. Called under the source lock.
    void (*callback)(void*, thread::WakePlacement) = nullptr;
    void* context = nullptr;
    // Read and write are the only transitions that data publication can
    // produce. Error, hangup and retirement always notify from the kernel.
    unsigned interest = ~0u;
};

// Source -> wait queue -> thread -> run queue. Consumers never hold a wait
// queue lock while registering/removing links or inspecting source state.
class PollSource {
public:
    void subscribe(PollLink& link);
    void unsubscribe(PollLink& link);
    /// A nonzero transition filters ordinary data hints only. Always broadcast
    /// invalidation, hangup, errors and lifetime changes (zero).
    void notify(thread::WakePlacement placement = thread::WakePlacement::ordinary,
                unsigned transition = 0);

    /// Counters are kernel-owned, pinned through detach and read-only to
    /// peers. Installation also accounts for links subscribed before connect.
    void waiter_counters(uint32_t* readable, uint32_t* writable);

    /// A device or PTY may expose a single level for all subscriptions.
    void waiter_counter(uint32_t* counter) {
        waiter_counters(counter, counter);
    }

    /// Arm before rechecking a persistent watch. A queued callback already
    /// guarantees a recheck, so another peer notification would be redundant.
    void interest(PollLink& link, unsigned events);

private:
    SpinLock lock_;
    PollLink* head_ = nullptr;
    uint32_t *readable_ = nullptr, *writable_ = nullptr;
    void adjust_interest(unsigned before, unsigned after);
};

long poll(uintptr_t address, uint64_t count, int timeout);
/// Convert a userspace relative timespec to an absolute monotonic deadline.
long poll_deadline(uintptr_t time, uint64_t& deadline);
long ppoll(uintptr_t address, uint64_t count, uintptr_t time, uintptr_t mask);
long event_wait(uintptr_t request);
long select(int count, uintptr_t reads, uintptr_t writes, uintptr_t exceptions, uintptr_t time,
            bool precise = false, uintptr_t mask = 0);
enum class TransportKind { channel, pipe, stream, packet, datagram };
long create_pair(uintptr_t address, unsigned flags, TransportKind kind);
long socket_message(int descriptor, uintptr_t address, size_t bytes, unsigned flags, bool sending);
long socket_message_header(int descriptor, uintptr_t address, unsigned flags, bool sending);
long socket_pair(int domain, int type, int protocol, uintptr_t address);
long socket_shutdown(int descriptor, int how);
/// Unnamed sockets have a two-byte sockaddr containing only AF_UNIX.
long socket_name(int descriptor, uintptr_t address, uintptr_t length);
long socket_option(int descriptor, int level, int option, uintptr_t value, uintptr_t length,
                   bool set);
}

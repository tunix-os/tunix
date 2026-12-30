// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/thread.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/wake_source.hpp>

namespace kernel::thread {
/// Synchronous handoffs can use a spare same-LLC core when the old CPU is busy.
/// Repeated direct stream exchanges may also use an idle core beyond that LLC.
/// This is a placement hint, with no priority or affinity change.
enum class WakePlacement { ordinary, handoff, stream };

enum class WaitResult { ready, timed_out, invalid, interrupted, clock_unavailable };

/**
 * Predicate executes under the queue lock, with IRQs masked; it must not block.
 * Publish the condition before wake*. Queue and predicate context must outlive
 * every waiter. Deadlines are absolute clock::now() nanoseconds.
 *
 * Predicate-based parking, not a counted notification channel.
 * Wait in thread context; keep the predicate/context alive through return. A
 * wakeup prompts another condition check and is not proof that work completed.
 * @see [Subsystem contract](synchronization.md)
 */
class WaitQueue {
public:
    using Predicate = bool (*)(void*);
    WaitResult wait(Predicate predicate, void* context, uint64_t deadline = UINT64_MAX,
                    bool interruptible = false, bool* parked = nullptr,
                    sched::WakeEnrollment enrollment = {});
    /// Wait for an absolute UTC deadline, including changes to the UTC anchor.
    WaitResult wait_realtime(Predicate, void*, uint64_t deadline, bool interruptible = false);
    /// Wake this thread only if its current wait belongs to this queue.
    void recheck(Thread&);
    /// Make one queued waiter runnable; caller does not acquire its execution budget.
    void wake_one(WakePlacement = WakePlacement::ordinary);
    /// Notify every currently queued waiter; predicates must still be rechecked.
    void wake_all(WakePlacement = WakePlacement::ordinary);
    /// A physical event can expedite a waiter enrolled for its owner snapshot.
    void wake_latency_sensitive(sched::WakeSource&, uint64_t event_owner);

private:
    friend struct Thread;
    friend class Mutex; // Slow unlock publishes ownership and wakes under one queue lock.
    SpinLock lock_;
    Thread* head_ = nullptr;
    Thread* tail_ = nullptr;
    void remove(Thread& thread);
    void wake(Thread& thread, WaitResult result, sched::WakeTicket ticket = {},
              WakePlacement = WakePlacement::ordinary);
};

/// Called after publishing a UTC anchor and before admitting another clock step.
bool prepare_realtime_waiters(size_t aps); // Before APs may register wall-clock waits.
void recheck_realtime_waiters(uint64_t generation, bool previous_valid, uint64_t previous,
                              uint64_t replacement);

/**
 * A sticky event publishes completion to all observers. Reusing it requires
 * the caller to serialize reset against both producers and waiters.
 *
 * One-shot completion state that can be observed by multiple waiters.
 * Create before publishing work, signal after publishing its result, and reset
 * only after all producers and consumers from the previous use are quiescent.
 * @see [Subsystem contract](synchronization.md)
 */
class Completion {
public:
    WaitResult wait(uint64_t deadline = UINT64_MAX);
    void signal(); ///< Sticky, wakes all; IRQ-safe.
    void reset();  ///< Caller serializes reuse against producers/consumers.

private:
    bool done_ = false;
    WaitQueue queue_;
};

/**
 * A sleeping, nonrecursive thread mutex. Queue wakeup retries acquisition;
 * it does not promise FIFO ownership transfer or permit hard-IRQ callers.
 *
 * Exclusive sleepable ownership for ordinary kernel threads.
 * Use for work that can park; use SpinLock/LockedIrq for IRQ-shared metadata.
 * A successful lock or try_lock must be paired with unlock by the same owner.
 * @see [Subsystem contract](synchronization.md)
 */
class Mutex {
public:
    bool lock(uint64_t deadline = UINT64_MAX);
    /// Attempt immediate ownership without parking; false leaves ownership unchanged.
    bool try_lock();
    void unlock();

private:
    // As in Linux kernel/locking/mutex.c, an aligned owner pointer with
    // no flags permits a single-CAS release. The waiter bit is conservative:
    // a timed-out registration can leave it set until the next unlock.
    static constexpr uintptr_t waiters = 1;
    uintptr_t owner_ = 0;
    WaitQueue queue_;
};

/**
 * Sleeping, writer-preferring topology lock. No recursion, upgrades, timed
 * acquisition, or IRQ callers. A pending writer closes admission to new readers.
 * Read leases return a counter token that must survive migration until unlock.
 * Callers must pair each successful acquisition with the matching unlock.
 *
 * Reader leases and exclusive writers for sleepable topology operations.
 * Carry the returned read token to unlock_shared even if the thread migrates.
 * Never upgrade a held read lease or recursively acquire this lock.
 * @see [Subsystem contract](mount-namespaces.md)
 */
template <unsigned Stripes> class StripedRwLock {
    static_assert(Stripes && !(Stripes & (Stripes - 1)));

public:
    bool lock();
    bool try_lock(); ///< Nonblocking exclusive admission; respects queued writers.
    void unlock();
    /// Acquire a read lease and return the token needed for migration-safe release.
    bool lock_shared(unsigned& token);

    /// Acquire using a caller-selected stripe, for ordered multi-lock leases.
    bool lock_shared_on(unsigned token) {
        return lock_shared_impl(token, true);
    }

    bool try_lock_shared(unsigned& token); ///< Nonblocking read admission; never queues.
    void unlock_shared(unsigned token);

private:
    bool lock_shared_impl(unsigned&, bool fixed);
    SpinLock state_lock_;
    bool blocked_ = false;

    struct alignas(64) Readers {
        unsigned count = 0;
    };

    Readers readers_[Stripes];
    unsigned writers_ = 0;
    Thread* owner_ = nullptr;
    WaitQueue readers_queue_;
    WaitQueue writers_queue_;
};

/// Topology and filesystem-wide leases use an independent line per CPU.
using RwLock = StripedRwLock<x86::max_cpus>;
/// Inode-local leases retain four reader stripes. This keeps unrelated cached
/// files from paying for two machine-wide arrays of cache lines apiece.
using InodeRwLock = StripedRwLock<4>;

/**
 * The caller owns a live thread reference. Joining temporarily adds another
 * reference and waits for execution retirement, but does not reap storage.
 */
WaitResult join(Thread& thread, uint64_t deadline = UINT64_MAX);
}

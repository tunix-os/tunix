#pragma once
#include <kernel/thread.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::thread {
enum class WaitResult { ready, timed_out, invalid, interrupted };

/**
 * Predicate executes under the queue lock, with IRQs masked; it must not block.
 * Publish the condition before wake*. Queue and predicate context must outlive
 * every waiter. Deadlines are absolute clock::now() nanoseconds.
 */
class WaitQueue {
public:
    using Predicate = bool (*)(void*);
    WaitResult wait(Predicate predicate, void* context, uint64_t deadline = UINT64_MAX,
                    bool interruptible = false);
    /// Make one queued waiter runnable; caller does not acquire its execution budget.
    void wake_one();
    /// Notify every currently queued waiter; predicates must still be rechecked.
    void wake_all();

private:
    friend struct Thread;
    SpinLock lock_;
    Thread* head_ = nullptr;
    Thread* tail_ = nullptr;
    void remove(Thread& thread);
    void wake(Thread& thread, WaitResult result);
};

/**
 * A sticky event publishes completion to all observers. Reusing it requires
 * the caller to serialize reset against both producers and waiters.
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
 */
class Mutex {
public:
    bool lock(uint64_t deadline = UINT64_MAX);
    /// Attempt immediate ownership without parking; false leaves ownership unchanged.
    bool try_lock();
    void unlock();

private:
    Thread* owner_ = nullptr;
    WaitQueue queue_;
};

/**
 * Sleeping, writer-preferring topology lock. No recursion, upgrades, timed
 * acquisition, or IRQ callers. A pending writer closes admission to new readers.
 * Read leases return a counter token that must survive migration until unlock.
 * Callers must pair each successful acquisition with the matching unlock.
 */
class RwLock {
public:
    bool lock();
    void unlock();
    /// Acquire a read lease and return the token needed for migration-safe release.
    bool lock_shared(unsigned& token);
    void unlock_shared(unsigned token);

private:
    SpinLock state_lock_;
    bool blocked_ = false;

    struct alignas(64) Readers {
        unsigned count = 0;
    };

    Readers readers_[x86::max_cpus];
    unsigned writers_ = 0;
    Thread* owner_ = nullptr;
    WaitQueue readers_queue_;
    WaitQueue writers_queue_;
};

/**
 * The caller owns a live thread reference. Joining temporarily adds another
 * reference and waits for execution retirement, but does not reap storage.
 */
WaitResult join(Thread& thread, uint64_t deadline = UINT64_MAX);
}

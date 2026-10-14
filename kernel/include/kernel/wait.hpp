#pragma once
#include <kernel/thread.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::thread {
enum class WaitResult { ready, timed_out, invalid, interrupted };

// Predicate executes under the queue lock, with IRQs masked; it must not block.
// Publish the condition before wake*. Queue and predicate context must outlive
// every waiter. Deadlines are absolute clock::now() nanoseconds.
class WaitQueue {
public:
    using Predicate = bool (*)(void*);
    WaitResult wait(Predicate predicate, void* context, uint64_t deadline = UINT64_MAX,
                    bool interruptible = false);
    void wake_one();
    void wake_all();

private:
    friend struct Thread;
    SpinLock lock_;
    Thread* head_ = nullptr;
    Thread* tail_ = nullptr;
    void remove(Thread& thread);
    void wake(Thread& thread, WaitResult result);
};

// A sticky event publishes completion to all observers. Reusing it requires
// the caller to serialize reset against both producers and waiters.
class Completion {
public:
    WaitResult wait(uint64_t deadline = UINT64_MAX);
    void signal(); // Sticky, wakes all; IRQ-safe.
    void reset();  // Caller serializes reuse against producers/consumers.
private:
    bool done_ = false;
    WaitQueue queue_;
};

// A sleeping, nonrecursive thread mutex. Queue wakeup retries acquisition;
// it does not promise FIFO ownership transfer or permit hard-IRQ callers.
class Mutex {
public:
    bool lock(uint64_t deadline = UINT64_MAX);
    bool try_lock();
    void unlock();

private:
    Thread* owner_ = nullptr;
    WaitQueue queue_;
};

// The caller owns a live thread reference. Joining temporarily adds another
// reference and waits for execution retirement, but does not reap storage.
WaitResult join(Thread& thread, uint64_t deadline = UINT64_MAX);
}

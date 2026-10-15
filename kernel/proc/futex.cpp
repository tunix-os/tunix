#include "user_internal.hpp"
#include <kernel/clock.hpp>
#include <kernel/user_deadline.hpp>

namespace kernel::user {
namespace {
struct Waiter {
    Space* space;
    uintptr_t address;
    uint32_t expected;
    bool notified = false, invalid = false;
    Waiter* next = nullptr;
    Waiter* previous = nullptr;
    thread::Thread* owner;
    thread::WaitQueue queue;
};

struct alignas(64) Bucket {
    SpinLock lock;
    Waiter* waiters = nullptr;
    Waiter* tail = nullptr;
};

Bucket buckets[64];

Bucket& bucket(Space& space, uintptr_t address) {
    return buckets[((reinterpret_cast<uintptr_t>(&space) >> 4) ^ (address >> 2)) % 64];
}

long wake(Space& space, uintptr_t address, unsigned count) {
    auto& b = bucket(space, address);
    unsigned woke = 0;
    {
        LockedIrq guard(b.lock);
        for (auto* waiter = b.waiters; waiter && woke < count; waiter = waiter->next)
            if (waiter->space == &space && waiter->address == address && !waiter->notified) {
                __atomic_store_n(&waiter->notified, true, __ATOMIC_RELEASE);
                // Bucket membership pins this stack-owned queue until notification
                // completes. Lock order is bucket -> queue -> thread -> run queue;
                // predicates and timer callbacks never acquire the bucket lock.
                waiter->queue.wake_one();
                ++woke;
            }
    }
    return woke;
}
}

long futex(uintptr_t address, int operation, uint32_t value, uintptr_t timeout) {
    auto& space = *current_task()->process->space;
    uint32_t observed;
    if ((address & 3))
        return -TU_EINVAL;
    // Populate outside the wait-queue spinlock; its predicate remains nonfaulting.
    if (!copy_from(space, &observed, address, sizeof(observed)))
        return -TU_EFAULT;
    operation &= ~TU_FUTEX_PRIVATE; // All supported mappings are private anonymous.
    if (operation == TU_FUTEX_WAKE) {
        if (int32_t(value) < 0)
            return -TU_EINVAL;
        return wake(space, address, value);
    }
    if (operation != TU_FUTEX_WAIT && operation != TU_FUTEX_WAIT_MONOTONIC)
        return -TU_ENOSYS;
    if (observed != value)
        return -TU_EAGAIN;
    uint64_t deadline = UINT64_MAX;
    if (timeout) {
        tunix_timespec duration;
        if (!copy_from(space, &duration, timeout, sizeof(duration)))
            return -TU_EFAULT;
        if (!wait_deadline(duration, clock::now(), operation == TU_FUTEX_WAIT_MONOTONIC, deadline))
            return -TU_EINVAL;
    } else if (operation == TU_FUTEX_WAIT_MONOTONIC) {
        return -TU_EINVAL;
    }
    Waiter waiter{&space, address, value, false, false, nullptr, nullptr, current_task()->thread,
                  {}};
    auto& b = bucket(space, address);
    {
        LockedIrq guard(b.lock);
        // FIFO insertion avoids systematically preferring the newest contender.
        waiter.previous = b.tail;
        if (b.tail)
            b.tail->next = &waiter;
        else
            b.waiters = &waiter;
        b.tail = &waiter;
    }
    const auto result = waiter.queue.wait(
        [](void* pointer) {
            auto& waiter = *static_cast<Waiter*>(pointer);
            if (__atomic_load_n(&waiter.notified, __ATOMIC_ACQUIRE))
                return true;
            uint32_t value;
            if (!load_word(*waiter.space, waiter.address, value)) {
                waiter.invalid = true;
                return true;
            }
            return value != waiter.expected;
        },
        &waiter, deadline, true);
    {
        LockedIrq guard(b.lock);
        if (waiter.previous)
            waiter.previous->next = waiter.next;
        else
            b.waiters = waiter.next;
        if (waiter.next)
            waiter.next->previous = waiter.previous;
        else
            b.tail = waiter.previous;
    }
    // Removal is the completion linearization point. A wake that claimed the
    // waiter before removal wins over a concurrent timeout or interruption;
    // otherwise those events consume no notification. Signals remain pending.
    if (waiter.notified)
        return 0;
    if (result == thread::WaitResult::invalid)
        return -TU_EINVAL;
    if (result == thread::WaitResult::interrupted)
        return -TU_EINTR;
    if (result == thread::WaitResult::timed_out)
        return -TU_ETIMEDOUT;
    if (waiter.invalid)
        return -TU_EFAULT;
    return -TU_EAGAIN;
}

void futex_wake_address(Space& space, uintptr_t address) {
    wake(space, address, UINT32_MAX);
}

void wake_futex_waiters() {
    for (auto& b : buckets) {
        LockedIrq guard(b.lock);
        for (auto* waiter = b.waiters; waiter; waiter = waiter->next)
            if (__atomic_load_n(&waiter->owner->interrupt_requested, __ATOMIC_ACQUIRE))
                waiter->queue.wake_one();
    }
}
}

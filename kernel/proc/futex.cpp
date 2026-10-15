#include "user_internal.hpp"
#include <kernel/clock.hpp>

namespace kernel::user {
namespace {
struct Waiter {
    Space* space;
    uintptr_t address;
    uint32_t expected;
    bool notified = false, invalid = false;
    Waiter* next = nullptr;
};

struct Bucket {
    SpinLock lock;
    Waiter* waiters = nullptr;
    thread::WaitQueue queue;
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
                ++woke;
            }
    }
    if (woke)
        b.queue.wake_all();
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
    if (operation != TU_FUTEX_WAIT)
        return -TU_ENOSYS;
    if (observed != value)
        return -TU_EAGAIN;
    uint64_t deadline = UINT64_MAX;
    if (timeout) {
        tunix_timespec duration;
        if (!copy_from(space, &duration, timeout, sizeof(duration)))
            return -TU_EFAULT;
        const auto now = clock::now();
        if (duration.tv_sec < 0 || duration.tv_nsec < 0 || duration.tv_nsec >= 1000000000 ||
            uint64_t(duration.tv_sec) >
                (UINT64_MAX - now - uint64_t(duration.tv_nsec)) / 1000000000)
            return -TU_EINVAL;
        deadline = now + uint64_t(duration.tv_sec) * 1000000000 + duration.tv_nsec;
    }
    Waiter waiter{&space, address, value};
    auto& b = bucket(space, address);
    {
        LockedIrq guard(b.lock);
        waiter.next = b.waiters;
        b.waiters = &waiter;
    }
    const auto result = b.queue.wait(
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
        auto** link = &b.waiters;
        while (*link != &waiter)
            link = &(*link)->next;
        *link = waiter.next;
    }
    if (result == thread::WaitResult::interrupted)
        return -TU_EINTR;
    if (result == thread::WaitResult::timed_out)
        return -TU_ETIMEDOUT;
    if (waiter.invalid)
        return -TU_EFAULT;
    return waiter.notified ? 0 : -TU_EAGAIN;
}

void futex_wake_address(Space& space, uintptr_t address) {
    wake(space, address, UINT32_MAX);
}

void wake_futex_waiters() {
    for (auto& b : buckets)
        b.queue.wake_all();
}
}

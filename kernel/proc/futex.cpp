// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <kernel/clock.hpp>
#include <kernel/futex_wait.hpp>
#include <kernel/user_deadline.hpp>
#include <tunix/futex_hash.hpp>

namespace kernel::user {
namespace {
using Waiter = FutexWaiter;

struct alignas(64) Bucket {
    SpinLock lock;
    Waiter* waiters = nullptr;
    Waiter* tail = nullptr;
};

Bucket buckets[64];
#if TUNIX_PERF_TESTS
struct alignas(64) Counters {
    tunix_futex_stats values;
};

OwnedArray<Counters> counters;

// All updates occur with local IRQs masked under a bucket lock. Remote snapshot
// loads are atomic; counters never add a shared cache line to the normal path.
#define COUNT(field)                                                                               \
    do {                                                                                           \
        auto& v = counters[x86::current_cpu().id.value].values.field;                              \
        __atomic_store_n(&v, __atomic_load_n(&v, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);         \
    } while (0)
#else
#define COUNT(field) ((void)0)
#endif

Bucket& bucket(const FutexKey& key) {
    const auto identity = key.object ? reinterpret_cast<uintptr_t>(key.object)
                                     : reinterpret_cast<uintptr_t>(key.space);
    return buckets[tunix::detail::futex_bucket(identity, key.object ? key.offset : key.address)];
}

bool same_key(const FutexKey& a, const FutexKey& b) {
    return a.object == b.object &&
           (a.object ? a.offset == b.offset : a.space == b.space && a.address == b.address);
}

struct KeyLease {
    FutexKey key;

    ~KeyLease() {
        release_futex_key(key);
    }
};

long wake_locked(const FutexKey& key, unsigned count, uint32_t mask = UINT32_MAX) {
    auto& b = bucket(key);
    unsigned woke = 0;
    COUNT(wake_calls);
    for (auto* waiter = b.waiters; waiter && woke < count; waiter = waiter->next) {
        COUNT(scanned);
        if ((waiter->mask & mask) && same_key(*waiter->key, key) && !waiter->notified &&
            !__atomic_load_n(&waiter->key->invalidated, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&waiter->notified, true, __ATOMIC_RELEASE);
            // Bucket membership pins this stack-owned queue until notification
            // completes. Lock order is bucket -> queue -> thread -> run queue;
            // predicates and timer callbacks never acquire the bucket lock.
            if (waiter->poll)
                waiter->poll->notify();
            else
                waiter->queue.wake_one();
            ++woke;
            COUNT(matched);
        }
    }
    return woke;
}

long wake(const FutexKey& key, unsigned count, uint32_t mask = UINT32_MAX) {
    LockedIrq guard(bucket(key).lock);
    return wake_locked(key, count, mask);
}

struct PairedWake {
    const FutexKey &first, &second;
    unsigned n1, n2;
    bool both = false;
    long count = 0;

    static bool valid(void* context) {
        const auto& op = *static_cast<PairedWake*>(context);
        return !__atomic_load_n(&op.first.invalidated, __ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&op.second.invalidated, __ATOMIC_ACQUIRE);
    }

    static void commit(void* context) {
        auto& op = *static_cast<PairedWake*>(context);
        op.count = wake_locked(op.first, op.n1);
        if (op.both)
            op.count += wake_locked(op.second, op.n2);
    }
};
}

long futex_wake_op(uintptr_t first, unsigned first_count, uintptr_t second, unsigned second_count,
                   bool private_key, FutexTransform transform, uint32_t operand) {
    if ((first | second) & 3 || first_count > INT32_MAX || second_count > INT32_MAX)
        return -TU_EINVAL;
    auto& space = *current_task()->process->space;
    KeyLease a, b;
    uint64_t observed;
    if (!acquire_futex_key(space, first, private_key, a.key, observed) ||
        !acquire_futex_key(space, second, private_key, b.key, observed))
        return -TU_EFAULT;
    // No key lookup, fault or COW while holding a bucket. Lock each bucket
    // once, in increasing array order, including when both keys are aliases.
    auto* x = &bucket(a.key);
    auto* y = &bucket(b.key);
    PairedWake pair{a.key, b.key, first_count, second_count};
    const FutexTransition action{&pair, PairedWake::commit, &(x < y ? x : y)->lock,
                                 PairedWake::valid, x == y ? nullptr : &(x < y ? y : x)->lock};
    for (;;) {
        const auto before = observed;
        const auto update = transform(uint32_t(before), operand);
        pair.both = update.wake_second;
        if (exchange_futex_word(space, b.key, observed, update.replacement, &action))
            return pair.count;
        // On contention, recompute *both* decisions against the new value.
        // A strong CAS with an unchanged word failed admission, not a race.
        if (before == observed)
            return -TU_EFAULT;
        if (thread::interruption_pending())
            return -TU_EINTR;
    }
}

void futex_subscribe(FutexWaiter& waiter) {
    auto& b = bucket(*waiter.key);
    {
        LockedIrq guard(b.lock);
        COUNT(admissions);
        // FIFO insertion avoids systematically preferring the newest contender.
        waiter.previous = b.tail;
        if (b.tail)
            b.tail->next = &waiter;
        else
            b.waiters = &waiter;
        b.tail = &waiter;
    }
}

void futex_unsubscribe(FutexWaiter& waiter) {
    auto& b = bucket(*waiter.key);
    {
        LockedIrq guard(b.lock);
        // Removal resolves truncation versus timeout/signal. A previously
        // claimed normal wake still wins; otherwise invalidation before removal
        // is reported even when the queue's timer fired at the same time.
        if (__atomic_load_n(&waiter.key->invalidated, __ATOMIC_ACQUIRE))
            waiter.invalid = true;
        if (waiter.previous)
            waiter.previous->next = waiter.next;
        else
            b.waiters = waiter.next;
        if (waiter.next)
            waiter.next->previous = waiter.previous;
        else
            b.tail = waiter.previous;
    }
}

#if TUNIX_PERF_TESTS
bool prepare_futex_statistics(size_t cpus) {
    return counters.allocate(cpus);
}
#endif

bool futex_statistics(tunix_futex_stats& out) {
#if TUNIX_PERF_TESTS
    out = {};
    for (const auto& c : counters) {
        out.admissions += __atomic_load_n(&c.values.admissions, __ATOMIC_RELAXED);
        out.wake_calls += __atomic_load_n(&c.values.wake_calls, __ATOMIC_RELAXED);
        out.scanned += __atomic_load_n(&c.values.scanned, __ATOMIC_RELAXED);
        out.matched += __atomic_load_n(&c.values.matched, __ATOMIC_RELAXED);
    }
    return true;
#else
    (void)out;
    return false;
#endif
}

long futex(uintptr_t address, int operation, uint64_t value, uintptr_t timeout, uint32_t mask) {
    auto& space = *current_task()->process->space;
    uint64_t observed;
    const auto command = operation & ~TU_FUTEX_PRIVATE;
    const bool realtime = command == TU_FUTEX_WAIT_REALTIME || command == TU_FUTEX_WAIT64_REALTIME;
    const bool wide = command == TU_FUTEX_WAIT64 || command == TU_FUTEX_WAIT64_MONOTONIC ||
                      command == TU_FUTEX_WAIT64_REALTIME;
    const bool absolute =
        realtime || command == TU_FUTEX_WAIT_MONOTONIC || command == TU_FUTEX_WAIT64_MONOTONIC;
    if (!wide)
        value = uint32_t(value);
    if ((address & (wide ? 7 : 3)))
        return -TU_EINVAL;

    // Pin the backing identity and populate outside bucket/queue locks. Shared
    // predicates read the retained object frame, not a potentially remapped VA.
    KeyLease lease;

    if (!acquire_futex_key(space, address, operation & TU_FUTEX_PRIVATE, lease.key, observed, wide))
        return -TU_EFAULT;
    operation &= ~TU_FUTEX_PRIVATE;
    if (operation == TU_FUTEX_WAKE) {
        if (int32_t(value) < 0)
            return -TU_EINVAL;
        if (__atomic_load_n(&lease.key.invalidated, __ATOMIC_ACQUIRE))
            return -TU_EFAULT;
        return wake(lease.key, value, mask);
    }
    if (operation != TU_FUTEX_WAIT && !absolute && !wide)
        return -TU_ENOSYS;
    if (observed != value)
        return -TU_EAGAIN;
    uint64_t deadline = UINT64_MAX;
    if (timeout) {
        tunix_timespec duration;
        if (!copy_from(space, &duration, timeout, sizeof(duration)))
            return -TU_EFAULT;
        if (!wait_deadline(duration, absolute ? 0 : clock::now(), absolute, deadline))
            return -TU_EINVAL;
    } else if (absolute) {
        return -TU_EINVAL;
    }
    Waiter waiter{&lease.key, value, false, false, nullptr, nullptr, current_task()->thread, {}};
    waiter.mask = mask;
    futex_subscribe(waiter);
    InterruptWait registration(waiter.queue);
    const auto probe = [](void* pointer) {
        auto& waiter = *static_cast<Waiter*>(pointer);
        if (__atomic_load_n(&waiter.notified, __ATOMIC_ACQUIRE))
            return true;
        uint64_t value;
        if (!load_futex_word(*waiter.key, value)) {
            waiter.invalid = true;
            return true;
        }
        return value != waiter.expected;
    };
    const auto result = realtime ? waiter.queue.wait_realtime(probe, &waiter, deadline, true)
                                 : waiter.queue.wait(probe, &waiter, deadline, true);
    futex_unsubscribe(waiter);
    // Removal is the completion linearization point. A wake that claimed the
    // waiter before removal wins over a concurrent timeout or interruption;
    // otherwise those events consume no notification. Signals remain pending.
    if (waiter.notified)
        return 0;
    if (waiter.invalid)
        return -TU_EFAULT;
    if (result == thread::WaitResult::invalid)
        return -TU_EINVAL;
    if (result == thread::WaitResult::clock_unavailable)
        return -TU_EIO;
    if (result == thread::WaitResult::interrupted)
        return -TU_EINTR;
    if (result == thread::WaitResult::timed_out)
        return -TU_ETIMEDOUT;
    return -TU_EAGAIN;
}

void futex_wake_address(Space& space, uintptr_t address) {
    const FutexKey key{&space, nullptr, address};
    wake(key, UINT32_MAX);
    FutexKey shared;
    uint64_t value;
    if (acquire_futex_key(space, address, false, shared, value)) {
        if (shared.object)
            wake(shared, UINT32_MAX);
        release_futex_key(shared);
    }
}

void futex_wake_key(const FutexKey& key, unsigned count) {
    wake(key, count);
}

bool futex_has_waiters(const FutexKey& key) {
    auto& b = bucket(key);
    LockedIrq guard(b.lock);
    for (auto* waiter = b.waiters; waiter; waiter = waiter->next)
        if (!waiter->notified && same_key(*waiter->key, key) &&
            !__atomic_load_n(&waiter->key->invalidated, __ATOMIC_ACQUIRE))
            return true;
    return false;
}

void futex_wake_invalidated() {
    for (auto& b : buckets) {
        LockedIrq guard(b.lock);
        for (auto* waiter = b.waiters; waiter; waiter = waiter->next) {
            if (!__atomic_load_n(&waiter->key->invalidated, __ATOMIC_ACQUIRE))
                continue;
            if (waiter->poll)
                waiter->poll->notify();
            else
                waiter->queue.wake_one();
        }
    }
}

}

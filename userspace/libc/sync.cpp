// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <pthread.h>
#include <semaphore.h>
#include <tunix/robust_mutex.h>
#include <tunix/priority_mutex.h>
#include "wait_internal.hpp"
#include "thread_internal.hpp"
extern "C" uint32_t __tunix_thread_tid();

namespace {
using namespace tunix::sync;
constexpr uint32_t destroyed = UINT32_MAX;
constexpr uint64_t waiter_unit = 1ull << 32;
constexpr unsigned all = INT32_MAX;

// These overlays are a native ABI implementation detail. may_alias permits
// accessing the opaque public storage without disabling alias analysis globally.
struct [[gnu::may_alias]] Mutex {
    uint32_t state, kind, depth, shared;
    uint64_t owner;
};

struct [[gnu::may_alias]] RobustMutex {
    tunix_robust_node node;
    uintptr_t previous; ///< Owner-local link, even for a process-shared mutex.
    uint32_t kind, depth;
};

struct RobustThread {
    tunix_robust_head head;
    uint64_t owner;
};

__thread RobustThread robust_thread;
using TryRobustUnlock = int (*)(uint64_t*, uintptr_t*, uint64_t, uint64_t);
TryRobustUnlock try_robust_unlock;
constexpr unsigned robust_attribute = 1u << 8;
constexpr unsigned shared_kind = TU_PMUTEX_SHARED;
constexpr unsigned protocol_shift = 9, protocol_mask = 3u << protocol_shift;
constexpr unsigned ceiling_shift = 11, ceiling_mask = 127u << ceiling_shift;

struct CondWaiter {
    CondWaiter *previous = nullptr, *next = nullptr;
    uint32_t notified = 0;
};

struct [[gnu::may_alias]] Condition {
    Lock lock;
    uint32_t clock;
    CondWaiter *head, *tail;
    pthread_mutex_t* binding;
    uint32_t shared, waiters;
    uint64_t sequence; // Shared conditions contain no process-local waiter pointers.
};

struct [[gnu::may_alias]] Attribute {
    uint64_t magic;
    int option, shared;
};

struct [[gnu::may_alias]] Semaphore {
    uint64_t state; // Low 32: tokens; high 32: registered waiters.
    uint32_t dead, shared;
};

struct [[gnu::may_alias]] Rwlock {
    uint64_t state; // Low 32: readers or exclusive bit; high 32: waiters.
    uint64_t owner;
    uint32_t dead, shared;
};

struct [[gnu::may_alias]] Barrier {
    uint64_t generation, active, sleepers;
    Lock lock;
    uint32_t count, arrived, shared;
};

constexpr uint32_t exclusive = 1u << 31;
constexpr uint64_t mutex_attr = 0x4d555458, cond_attr = 0x434f4e44, rw_attr = 0x52574c4b;
static_assert(__atomic_always_lock_free(8, nullptr));
static_assert(sizeof(Mutex) <= sizeof(pthread_mutex_t));
static_assert(sizeof(RobustMutex) == sizeof(pthread_mutex_t));
static_assert(offsetof(Mutex, kind) == 4 && offsetof(RobustMutex, node) == 0);
static_assert(sizeof(Condition) <= sizeof(pthread_cond_t));
static_assert(sizeof(Attribute) <= sizeof(pthread_mutexattr_t));
static_assert(sizeof(Semaphore) <= sizeof(sem_t));
static_assert(sizeof(Rwlock) <= sizeof(pthread_rwlock_t));
static_assert(sizeof(Barrier) == sizeof(pthread_barrier_t));

template <typename Private, typename Public> Private& object(Public* p) {
    return *reinterpret_cast<Private*>(p);
}

uint32_t* low_word(uint64_t* state) {
    // Native little-endian ABI. x86 aligned 64-bit CAS and the kernel's aligned
    // 32-bit futex observation operate on the same atomic storage.
    return reinterpret_cast<uint32_t*>(state);
}

uint64_t identity(bool shared = false) {
    return shared ? uint64_t(__tunix_thread_tid()) : pthread_self();
}

uint32_t mutex_kind(const Mutex& mutex) {
    return __atomic_load_n(&mutex.kind, __ATOMIC_RELAXED);
}

bool is_robust(uint32_t kind) {
    return (kind & uint32_t(TU_ROBUST_TAG >> 32)) && kind != destroyed;
}

RobustMutex& robust_at(uintptr_t entry) {
    return *reinterpret_cast<RobustMutex*>(entry & ~TU_ROBUST_SHARED);
}

uintptr_t robust_entry(const RobustMutex& mutex) {
    return uintptr_t(&mutex) | ((mutex.kind & shared_kind) ? TU_ROBUST_SHARED : 0);
}

void link_robust(RobustMutex& mutex, RobustThread& thread, uintptr_t entry) {
    mutex.previous = 0;
    mutex.node.next = thread.head.first;
    if (mutex.node.next)
        robust_at(mutex.node.next).previous = entry;
    __atomic_store_n(&thread.head.first, entry, __ATOMIC_RELEASE);
}

void unlink_robust(RobustMutex& mutex, RobustThread& thread) {
    auto* forward = mutex.previous ? &robust_at(mutex.previous).node.next : &thread.head.first;
    __atomic_store_n(forward, mutex.node.next, __ATOMIC_RELEASE);
    if (mutex.node.next)
        robust_at(mutex.node.next).previous = mutex.previous;
}

int robust_acquire(RobustMutex& mutex, bool try_only, const timespec* timeout, clockid_t clock) {
    auto& thread = robust_thread;
    if (!thread.owner) {
        const auto registered =
            tunix_syscall6(TU_ROBUST_REGISTER, uintptr_t(&thread.head), 0, 0, 0, 0, 0);
        if (registered < 0)
            return int(-registered);
        thread.owner = uint64_t(registered);
    }
    auto& word = mutex.node.state;
    uint64_t value = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
    const auto kind = mutex.kind & ~shared_kind;
    if ((value & TU_ROBUST_OWNER) == thread.owner && kind != PTHREAD_MUTEX_NORMAL) {
        if (kind == PTHREAD_MUTEX_ERRORCHECK)
            return try_only ? EBUSY : EDEADLK;
        if (mutex.depth == UINT32_MAX)
            return EAGAIN;
        ++mutex.depth;
        return 0;
    }
    const auto entry = robust_entry(mutex);
    __atomic_store_n(&thread.head.pending, entry, __ATOMIC_RELEASE);
    int result;
    for (;;) {
        if (value & TU_ROBUST_BROKEN) {
            result = ENOTRECOVERABLE;
            break;
        }
        if (!(value & TU_ROBUST_OWNER)) {
            if (!__atomic_compare_exchange_n(&word, &value, value | thread.owner, false,
                                             __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                continue;
            mutex.depth = 1;
            link_robust(mutex, thread, entry);
            result = value & TU_ROBUST_DIED ? EOWNERDEAD : 0;
            break;
        }
        if (try_only) {
            result = EBUSY;
            break;
        }
        if (!(value & TU_ROBUST_WAITERS)) {
            brief_wait(low_word(&word), uint32_t(value), WaitKind::lock);
            if (!__atomic_compare_exchange_n(&word, &value, value | TU_ROBUST_WAITERS, false,
                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                continue;
            value |= TU_ROBUST_WAITERS;
        }
        result = park64(&word, value, timeout, mutex.kind & shared_kind, clock);
        if (result && result != EINTR && result != EAGAIN)
            break;
        value = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
    }
    __atomic_store_n(&thread.head.pending, uintptr_t(0), __ATOMIC_RELEASE);
    return result;
}

int robust_release(RobustMutex& mutex) {
    auto& thread = robust_thread;
    auto& word = mutex.node.state;
    const auto value = __atomic_load_n(&word, __ATOMIC_RELAXED);
    if (!thread.owner || (value & TU_ROBUST_OWNER) != thread.owner)
        return EPERM;
    if (mutex.depth > 1) {
        --mutex.depth;
        return 0;
    }
    const auto entry = robust_entry(mutex);
    __atomic_store_n(&thread.head.pending, entry, __ATOMIC_RELEASE);
    unlink_robust(mutex, thread);
    const uint64_t released = TU_ROBUST_TAG | (value & TU_ROBUST_DIED ? TU_ROBUST_BROKEN : 0);
    if (!(value & TU_ROBUST_WAITERS) && try_robust_unlock &&
        try_robust_unlock(&word, &thread.head.pending, value, released))
        return 0;
    const auto result = tunix_syscall6(TU_ROBUST_UNLOCK, entry, 0, 0, 0, 0, 0);
    if (result < 0) {
        link_robust(mutex, thread, entry);
        __atomic_store_n(&thread.head.pending, uintptr_t(0), __ATOMIC_RELEASE);
    }
    return int(-result);
}

bool protect_mutex(const RobustMutex& mutex) {
    return mutex.kind & TU_PMUTEX_PROTECT;
}

bool priority_mutex(const RobustMutex& mutex) {
    return mutex.kind & (TU_PMUTEX_PROTECT | TU_PMUTEX_INHERIT);
}

unsigned protect_ceiling(uint64_t word) {
    return unsigned((word & TU_PMUTEX_CEILING) >> TU_PMUTEX_CEILING_SHIFT);
}

long priority_call(RobustMutex& mutex, unsigned operation, uint64_t value = 0) {
    return tunix_syscall6(TU_PRIORITY_MUTEX, operation, uintptr_t(&mutex.node.state), mutex.kind,
                          value, 0, 0);
}

int priority_acquire(RobustMutex& mutex, unsigned operation, const timespec* timeout,
                     clockid_t clock) {
    auto& word = mutex.node.state;
    for (;;) {
        auto observed = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
        auto result = priority_call(mutex, operation, observed);
        if (result == -EBUSY && operation == TU_PMUTEX_LOCK && (mutex.kind & TU_PMUTEX_INHERIT)) {
            const auto flags = mutex.kind | (clock == CLOCK_REALTIME ? TU_PMUTEX_REALTIME : 0);
            result = tunix_syscall6(TU_PRIORITY_MUTEX, TU_PMUTEX_WAIT_INHERIT, uintptr_t(&word),
                                    flags, 0, uintptr_t(timeout), 0);
        }
        if (result > 0 || result == -EOWNERDEAD) {
            mutex.depth = result > 0 ? unsigned(result) : 1;
            return result == -EOWNERDEAD ? EOWNERDEAD : 0;
        }
        if (result == -EAGAIN || result == -EINTR)
            continue; // Retry the same absolute deadline after a race or signal.
        if (result != -EBUSY || operation == TU_PMUTEX_TRYLOCK)
            return result == -EOVERFLOW ? EAGAIN : int(-result);
        if (!(observed & TU_PMUTEX_OWNER))
            continue;
        if (!(observed & TU_ROBUST_WAITERS)) {
            brief_wait(low_word(&word), uint32_t(observed), WaitKind::lock);
            if (!__atomic_compare_exchange_n(&word, &observed, observed | TU_ROBUST_WAITERS, false,
                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                continue;
            observed |= TU_ROBUST_WAITERS;
        }
        const int error = park64(&word, observed, timeout, mutex.kind & shared_kind, clock);
        if (error && error != EINTR && error != EAGAIN)
            return error;
    }
}

int priority_release(RobustMutex& mutex) {
    const auto result = priority_call(mutex, TU_PMUTEX_UNLOCK);
    if (result > 0)
        mutex.depth = unsigned(result);
    return result < 0 ? int(-result) : 0;
}

unsigned attr_ceiling(const Attribute& attr) {
    const auto value = (unsigned(attr.option) & ceiling_mask) >> ceiling_shift;
    return value ? value : unsigned(TU_SCHED_RT_MIN);
}

int mutex_acquire(pthread_mutex_t* public_mutex, bool try_only, const timespec* timeout,
                  clockid_t clock = CLOCK_MONOTONIC) {
    if (!public_mutex)
        return EINVAL;
    auto& m = object<Mutex>(public_mutex);
    const auto kind = mutex_kind(m);
    if (is_robust(kind)) {
        auto& robust = object<RobustMutex>(public_mutex);
        if (priority_mutex(robust))
            return priority_acquire(robust, try_only ? TU_PMUTEX_TRYLOCK : TU_PMUTEX_LOCK, timeout,
                                    clock);
        return robust_acquire(robust, try_only, timeout, clock);
    }
    if (kind > PTHREAD_MUTEX_RECURSIVE)
        return EINVAL;
    const auto self = kind ? identity(m.shared) : 0;
    if (kind && !self)
        return ENOSYS;
    if (kind && __atomic_load_n(&m.owner, __ATOMIC_RELAXED) == self) {
        if (kind != PTHREAD_MUTEX_RECURSIVE)
            return try_only ? EBUSY : EDEADLK;
        if (m.depth == UINT32_MAX)
            return EAGAIN;
        ++m.depth;
        return 0;
    }
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&m.state, &expected, 1, false, __ATOMIC_ACQUIRE,
                                     __ATOMIC_RELAXED)) {
        if (try_only)
            return EBUSY;
        brief_wait(&m.state, expected, WaitKind::lock);
        // State 2 records a wake obligation before futex admission. A barging
        // fast-path owner may reset it to 1; this waiter republishes 2 before
        // sleeping. Timeout never clears another waiter's obligation.
        while (__atomic_exchange_n(&m.state, 2, __ATOMIC_ACQUIRE)) {
            const int error = park(&m.state, 2, timeout, m.shared, clock);
            if (error != 0 && error != EINTR && error != EAGAIN)
                return error;
        }
    }
    if (kind) {
        m.depth = 1;
        __atomic_store_n(&m.owner, self, __ATOMIC_RELAXED);
    }
    return 0;
}

void remove(Condition& c, CondWaiter& w) {
    if (w.previous)
        w.previous->next = w.next;
    else
        c.head = w.next;
    if (w.next)
        w.next->previous = w.previous;
    else
        c.tail = w.previous;
    if (!c.head)
        c.binding = nullptr;
}

void notify_private_locked(Condition& condition, bool broadcast) {
    for (auto* waiter = condition.head; waiter; waiter = waiter->next) {
        if (load(&waiter->notified))
            continue;
        __atomic_store_n(&waiter->notified, 1, __ATOMIC_RELEASE);
        wake(&waiter->notified);
        if (!broadcast)
            break;
    }
}

int shared_condition_wait(Condition& c, pthread_mutex_t* mutex, const timespec* timeout,
                          clockid_t clock) {
    const auto& basic = object<Mutex>(mutex);
    const bool shared = is_robust(mutex_kind(basic))
                            ? (object<RobustMutex>(mutex).kind & shared_kind) != 0
                            : basic.shared;
    if (!shared)
        return EINVAL;
    c.lock.lock(true);
    if (c.clock == destroyed || c.waiters == UINT32_MAX) {
        c.lock.unlock(true);
        return c.clock == destroyed ? EINVAL : EAGAIN;
    }
    const auto sequence = __atomic_load_n(&c.sequence, __ATOMIC_ACQUIRE);
    ++c.waiters;
    int error = pthread_mutex_unlock(mutex);
    if (error) {
        --c.waiters;
        c.lock.unlock(true);
        return error;
    }
    c.lock.unlock(true);
    brief_wait(low_word(&c.sequence), uint32_t(sequence));
    while (__atomic_load_n(&c.sequence, __ATOMIC_ACQUIRE) == sequence) {
        error = park64(&c.sequence, sequence, timeout, true, clock, Cancellation::deferred);
        if (error && error != EAGAIN && error != EINTR)
            break;
    }
    c.lock.lock(true);
    const bool notified = __atomic_load_n(&c.sequence, __ATOMIC_ACQUIRE) != sequence;
    const bool canceled = error == ECANCELED || tunix::thread::cancellation_point(0) < 0;
    --c.waiters;
    if (canceled && notified && c.waiters)
        wake(low_word(&c.sequence), 1, true);
    c.lock.unlock(true);
    const auto acquired = mutex_acquire(mutex, false, nullptr);
    if (canceled)
        pthread_exit(PTHREAD_CANCELED);
    return acquired ? acquired : notified ? 0 : error;
}

int condition_wait(pthread_cond_t* public_cond, pthread_mutex_t* mutex, const timespec* timeout,
                   clockid_t clock = CLOCK_MONOTONIC) {
    pthread_testcancel();
    if (!public_cond || !mutex)
        return EINVAL;
    auto& c = object<Condition>(public_cond);
    auto& m = object<Mutex>(mutex);
    const auto kind = mutex_kind(m);
    const bool robust = is_robust(kind);
    const auto& recovery = object<RobustMutex>(mutex);
    if ((robust ? recovery.kind & TU_PMUTEX_TYPE : kind) == PTHREAD_MUTEX_RECURSIVE &&
        (robust ? recovery.depth : m.depth) != 1)
        return EINVAL;
    if (c.shared)
        return shared_condition_wait(c, mutex, timeout, clock);
    CondWaiter waiter;
    c.lock.lock();
    if (c.clock == destroyed || (c.binding && c.binding != mutex)) {
        c.lock.unlock();
        return EINVAL;
    }
    c.binding = mutex;
    waiter.previous = c.tail;
    if (c.tail)
        c.tail->next = &waiter;
    else
        c.head = &waiter;
    c.tail = &waiter;
    // Registration precedes release, so a concurrent signal cannot be lost.
    int error = pthread_mutex_unlock(mutex);
    if (error) {
        remove(c, waiter);
        c.lock.unlock();
        return error;
    }
    c.lock.unlock();
    brief_wait(&waiter.notified, 0);
    while (!load(&waiter.notified)) {
        error = park(&waiter.notified, 0, timeout, false, clock, Cancellation::deferred);
        if (error && error != EINTR && error != EAGAIN)
            break;
    }
    c.lock.lock();
    // A signal can win the futex wake while cancellation is already pending.
    // Resolve both before removing the stack registration. If cancellation
    // wins, pass the notification to another waiter under the same lock.
    const bool notified = load(&waiter.notified);
    const bool canceled = error == ECANCELED || tunix::thread::cancellation_point(0) < 0;
    remove(c, waiter);
    if (canceled && notified)
        notify_private_locked(c, false);
    c.lock.unlock();
    const int acquired = mutex_acquire(mutex, false, nullptr);
    if (canceled)
        pthread_exit(PTHREAD_CANCELED);
    return acquired ? acquired : notified ? 0 : error;
}

struct OnceFrame {
    pthread_once_t* once;
    OnceFrame* previous;
    // A TLS address identifies the owner without taking the thread registry lock.
    OnceFrame** owner;
    OnceFrame *previous_active = nullptr, *next_active = nullptr;
};

__thread OnceFrame* initializing;
Lock once_lock{};
OnceFrame* active_once;

void unlink_once(OnceFrame& frame) {
    if (frame.previous_active)
        frame.previous_active->next_active = frame.next_active;
    else
        active_once = frame.next_active;
    if (frame.next_active)
        frame.next_active->previous_active = frame.previous_active;
}

int sem_result(int error) {
    if (!error)
        return 0;
    errno = error;
    return -1;
}

int semaphore_wait(sem_t* public_sem, bool try_only, const timespec* timeout,
                   clockid_t clock = CLOCK_MONOTONIC) {
    if (!try_only)
        pthread_testcancel();
    if (!public_sem)
        return EINVAL;
    auto& s = object<Semaphore>(public_sem);
    if (s.dead)
        return EINVAL;
    uint64_t value = __atomic_load_n(&s.state, __ATOMIC_RELAXED);
    while (uint32_t(value)) {
        if (__atomic_compare_exchange_n(&s.state, &value, value - 1, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED))
            return 0;
    }
    if (try_only)
        return EAGAIN;
    __atomic_fetch_add(&s.state, waiter_unit, __ATOMIC_RELAXED);
    brief_wait(low_word(&s.state), 0);
    int error = 0;
    for (;;) {
        value = __atomic_load_n(&s.state, __ATOMIC_RELAXED);
        if (uint32_t(value)) {
            if (__atomic_compare_exchange_n(&s.state, &value, value - 1 - waiter_unit, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                return 0;
        } else {
            error = park(low_word(&s.state), 0, timeout, s.shared, clock, Cancellation::deferred);
            if (error && error != EAGAIN)
                break;
        }
    }
    __atomic_fetch_sub(&s.state, waiter_unit, __ATOMIC_RELAXED);
    // A concurrent post may have handed this waiter the only wake. Pass it
    // on if this cancellation left a token available for another sleeper.
    if (error == ECANCELED) {
        if (uint32_t(__atomic_load_n(&s.state, __ATOMIC_ACQUIRE)))
            wake(low_word(&s.state), 1, s.shared);
        pthread_exit(PTHREAD_CANCELED);
    }
    return error;
}

int rw_acquire(pthread_rwlock_t* public_rw, bool writer, bool try_only, const timespec* timeout,
               clockid_t clock = CLOCK_MONOTONIC) {
    if (!public_rw)
        return EINVAL;
    auto& r = object<Rwlock>(public_rw);
    if (r.dead)
        return EINVAL;
    if (writer && !identity(r.shared))
        return ENOSYS;
    uint64_t value = __atomic_load_n(&r.state, __ATOMIC_RELAXED);
    bool waiting = false;
    for (;;) {
        const auto active = uint32_t(value);
        if (writer ? active == 0 : !(active & exclusive)) {
            if (!writer && active == exclusive - 1) {
                if (waiting)
                    __atomic_fetch_sub(&r.state, waiter_unit, __ATOMIC_RELAXED);
                return EAGAIN;
            }
            const uint64_t next = value + (writer ? exclusive : 1) - (waiting ? waiter_unit : 0);
            if (__atomic_compare_exchange_n(&r.state, &value, next, false, __ATOMIC_ACQUIRE,
                                            __ATOMIC_RELAXED)) {
                if (writer)
                    __atomic_store_n(&r.owner, identity(r.shared), __ATOMIC_RELAXED);
                return 0;
            }
            continue;
        }
        if (try_only)
            return EBUSY;
        if (active == exclusive && identity(r.shared) &&
            __atomic_load_n(&r.owner, __ATOMIC_RELAXED) == identity(r.shared)) {
            if (waiting)
                __atomic_fetch_sub(&r.state, waiter_unit, __ATOMIC_RELAXED);
            return EDEADLK;
        }
        if (!waiting) {
            __atomic_fetch_add(&r.state, waiter_unit, __ATOMIC_RELAXED);
            waiting = true;
            brief_wait(low_word(&r.state), active, WaitKind::lock);
        } else {
            const int error = park(low_word(&r.state), active, timeout, r.shared, clock);
            if (error && error != EINTR && error != EAGAIN) {
                __atomic_fetch_sub(&r.state, waiter_unit, __ATOMIC_RELAXED);
                return error;
            }
        }
        value = __atomic_load_n(&r.state, __ATOMIC_RELAXED);
    }
}

timespec clamped(const timespec* time) {
    return time->tv_sec < 0 ? timespec{0, 0} : *time;
}
}

extern "C" {
int pthread_barrierattr_init(pthread_barrierattr_t* attr) {
    if (!attr)
        return EINVAL;
    attr->__shared = PTHREAD_PROCESS_PRIVATE;
    return 0;
}

int pthread_barrierattr_destroy(pthread_barrierattr_t* attr) {
    if (!attr || attr->__shared > PTHREAD_PROCESS_SHARED)
        return EINVAL;
    attr->__shared = destroyed;
    return 0;
}

int pthread_barrierattr_getpshared(const pthread_barrierattr_t* attr, int* shared) {
    if (!attr || !shared || attr->__shared > PTHREAD_PROCESS_SHARED)
        return EINVAL;
    *shared = int(attr->__shared);
    return 0;
}

int pthread_barrierattr_setpshared(pthread_barrierattr_t* attr, int shared) {
    if (!attr || attr->__shared > PTHREAD_PROCESS_SHARED ||
        (shared != PTHREAD_PROCESS_SHARED && shared != PTHREAD_PROCESS_PRIVATE))
        return EINVAL;
    attr->__shared = unsigned(shared);
    return 0;
}

int pthread_barrier_init(pthread_barrier_t* storage, const pthread_barrierattr_t* attr,
                         unsigned count) {
    const unsigned shared = attr ? attr->__shared : unsigned(PTHREAD_PROCESS_PRIVATE);
    if (!storage || !count || shared > PTHREAD_PROCESS_SHARED)
        return EINVAL;
    object<Barrier>(storage) = {0, 0, 0, {}, count, 0, shared};
    return 0;
}

int pthread_barrier_destroy(pthread_barrier_t* storage) {
    if (!storage)
        return EINVAL;
    auto& barrier = object<Barrier>(storage);
    barrier.lock.lock(barrier.shared);
    int result = EINVAL;
    if (barrier.count) {
        if (__atomic_load_n(&barrier.active, __ATOMIC_ACQUIRE))
            result = EBUSY;
        else {
            barrier.count = 0;
            result = 0;
        }
    }
    barrier.lock.unlock(barrier.shared);
    return result;
}

int pthread_barrier_wait(pthread_barrier_t* storage) {
    if (!storage)
        return EINVAL;
    auto& barrier = object<Barrier>(storage);
    const bool shared = barrier.shared;
    barrier.lock.lock(shared);
    if (!barrier.count) {
        barrier.lock.unlock(shared);
        return EINVAL;
    }
    __atomic_add_fetch(&barrier.active, 1, __ATOMIC_RELAXED);
    const auto generation = __atomic_load_n(&barrier.generation, __ATOMIC_RELAXED);
    const bool serial = ++barrier.arrived == barrier.count;
    if (serial) {
        barrier.arrived = 0;
        __atomic_store_n(&barrier.generation, generation + 1, __ATOMIC_SEQ_CST);
    }
    barrier.lock.unlock(shared);
    int result = serial ? PTHREAD_BARRIER_SERIAL_THREAD : 0;
    if (serial && __atomic_load_n(&barrier.sleepers, __ATOMIC_SEQ_CST))
        wake(low_word(&barrier.generation), all, shared);
    if (!serial && __atomic_load_n(&barrier.generation, __ATOMIC_ACQUIRE) == generation) {
        brief_wait(low_word(&barrier.generation), uint32_t(generation));
        // Either the completing participant sees enrollment or the enrolled
        // waiter sees the newly published generation before entering the futex.
        __atomic_add_fetch(&barrier.sleepers, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&barrier.generation, __ATOMIC_SEQ_CST) == generation) {
            const int error = park64(&barrier.generation, generation, nullptr, shared);
            if (error && error != EINTR && error != EAGAIN) {
                result = error;
                break;
            }
        }
        __atomic_sub_fetch(&barrier.sleepers, 1, __ATOMIC_RELAXED);
    }
    __atomic_sub_fetch(&barrier.active, 1, __ATOMIC_RELEASE);
    return result;
}

int pthread_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a) {
    if (!m || (a && object<const Attribute>(a).magic != mutex_attr))
        return EINVAL;
    *m = {};
    if (a) {
        const auto& attributes = object<const Attribute>(a);
        const auto kind = attributes.option & TU_PMUTEX_TYPE;
        const auto protocol = (unsigned(attributes.option) & protocol_mask) >> protocol_shift;
        if (protocol == PTHREAD_PRIO_PROTECT || protocol == PTHREAD_PRIO_INHERIT) {
            if (tunix_syscall6(TU_THREAD_SCHEDULE, TU_SCHED_MAX, SCHED_FIFO, 0, 0, 0, 0) < 0)
                return ENOTSUP;
            auto& mutex = object<RobustMutex>(m);
            const bool protect = protocol == PTHREAD_PRIO_PROTECT;
            const auto ceiling = protect ? attr_ceiling(attributes) : 0;
            mutex.node.state = TU_ROBUST_TAG | (uint64_t(ceiling) << TU_PMUTEX_CEILING_SHIFT);
            mutex.kind = kind | (attributes.shared ? shared_kind : 0) |
                         (protect ? TU_PMUTEX_PROTECT : TU_PMUTEX_INHERIT) |
                         (attributes.option & robust_attribute ? TU_PMUTEX_ROBUST : 0);
        } else if (attributes.option & robust_attribute) {
            auto& mutex = object<RobustMutex>(m);
            mutex.node.state = TU_ROBUST_TAG;
            mutex.kind = kind | (attributes.shared ? shared_kind : 0);
        } else {
            auto& mutex = object<Mutex>(m);
            mutex.kind = kind;
            mutex.shared = attributes.shared;
        }
    }
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t* m) {
    if (!m)
        return EINVAL;
    auto& normal = object<Mutex>(m);
    const auto kind = mutex_kind(normal);
    if (is_robust(kind)) {
        auto& mutex = object<RobustMutex>(m);
        auto& state = mutex.node.state;
        const auto owner_mask = priority_mutex(mutex) ? TU_PMUTEX_OWNER : TU_ROBUST_OWNER;
        if (__atomic_load_n(&state, __ATOMIC_RELAXED) & owner_mask)
            return EBUSY;
        __atomic_store_n(&state, uint64_t(destroyed) << 32, __ATOMIC_RELAXED);
        return 0;
    }
    if (kind > PTHREAD_MUTEX_RECURSIVE)
        return EINVAL;
    if (load(&normal.state))
        return EBUSY;
    normal.kind = destroyed;
    return 0;
}

int pthread_mutex_lock(pthread_mutex_t* m) {
    return mutex_acquire(m, false, nullptr);
}

int pthread_mutex_trylock(pthread_mutex_t* m) {
    return mutex_acquire(m, true, nullptr);
}

int pthread_mutex_unlock(pthread_mutex_t* public_mutex) {
    if (!public_mutex)
        return EINVAL;
    auto& m = object<Mutex>(public_mutex);
    const auto kind = mutex_kind(m);
    if (is_robust(kind)) {
        auto& robust = object<RobustMutex>(public_mutex);
        return priority_mutex(robust) ? priority_release(robust) : robust_release(robust);
    }
    if (kind > PTHREAD_MUTEX_RECURSIVE)
        return EINVAL;
    if (kind) {
        const auto self = identity(m.shared);
        if (!self || __atomic_load_n(&m.owner, __ATOMIC_RELAXED) != self)
            return EPERM;
        if (--m.depth)
            return 0;
        __atomic_store_n(&m.owner, 0, __ATOMIC_RELAXED);
    }
    if (__atomic_exchange_n(&m.state, 0, __ATOMIC_RELEASE) == 2)
        wake(&m.state, 1, m.shared);
    return 0;
}

int pthread_mutex_getprioceiling(const pthread_mutex_t* mutex, int* priority) {
    if (!mutex || !priority || !is_robust(mutex_kind(object<const Mutex>(mutex))))
        return EINVAL;
    const auto& protected_mutex = object<const RobustMutex>(mutex);
    if (!protect_mutex(protected_mutex))
        return EINVAL;
    *priority =
        int(protect_ceiling(__atomic_load_n(&protected_mutex.node.state, __ATOMIC_ACQUIRE)));
    return 0;
}

int pthread_mutex_setprioceiling(pthread_mutex_t* mutex, int priority, int* previous) {
    if (!mutex || !previous || priority < TU_SCHED_RT_MIN || priority > TU_SCHED_RT_MAX ||
        !is_robust(mutex_kind(object<Mutex>(mutex))))
        return EINVAL;
    auto& protected_mutex = object<RobustMutex>(mutex);
    if (!protect_mutex(protected_mutex))
        return EINVAL;
    if (const auto error =
            priority_acquire(protected_mutex, TU_PMUTEX_LOCK_FOR_UPDATE, nullptr, CLOCK_MONOTONIC))
        return error;
    const auto old = priority_call(protected_mutex, TU_PMUTEX_SET_CEILING, unsigned(priority));
    if (old < 0) {
        priority_release(protected_mutex);
        return int(-old);
    }
    const auto depth = unsigned(uint64_t(old) >> TU_PMUTEX_RESULT_SHIFT);
    if (depth)
        protected_mutex.depth = depth;
    *previous = int(unsigned(old) & ((1u << TU_PMUTEX_RESULT_SHIFT) - 1));
    return 0;
}

int pthread_mutex_consistent(pthread_mutex_t* mutex) {
    if (!mutex || !is_robust(mutex_kind(object<Mutex>(mutex))))
        return EINVAL;
    auto& robust = object<RobustMutex>(mutex);
    if (priority_mutex(robust))
        return int(-priority_call(robust, TU_PMUTEX_CONSISTENT));
    if (!robust_thread.owner)
        return EINVAL;
    auto& state = robust.node.state;
    const auto value = __atomic_load_n(&state, __ATOMIC_RELAXED);
    if (!(value & TU_ROBUST_DIED) || (value & TU_ROBUST_OWNER) != robust_thread.owner)
        return EINVAL;
    __atomic_fetch_and(&state, ~uint64_t(TU_ROBUST_DIED), __ATOMIC_RELAXED);
    return 0;
}

int pthread_mutex_clocklock(pthread_mutex_t* m, clockid_t clock, const timespec* time) {
    const int error = deadline(clock, time);
    if (error)
        return error;
    const auto absolute = clamped(time);
    return mutex_acquire(m, false, &absolute, clock);
}

int pthread_mutex_timedlock(pthread_mutex_t* m, const timespec* time) {
    return pthread_mutex_clocklock(m, CLOCK_REALTIME, time);
}

int pthread_cond_init(pthread_cond_t* c, const pthread_condattr_t* a) {
    if (!c || (a && object<const Attribute>(a).magic != cond_attr))
        return EINVAL;
    *c = {};
    object<Condition>(c).clock = a ? object<const Attribute>(a).option : CLOCK_REALTIME;
    object<Condition>(c).shared = a ? object<const Attribute>(a).shared : 0;
    return 0;
}

int pthread_cond_destroy(pthread_cond_t* public_cond) {
    if (!public_cond)
        return EINVAL;
    auto& c = object<Condition>(public_cond);
    c.lock.lock(c.shared);
    const int error = c.clock == destroyed                              ? EINVAL
                      : (c.shared ? c.waiters != 0 : c.head != nullptr) ? EBUSY
                                                                        : 0;
    if (!error)
        c.clock = destroyed;
    c.lock.unlock(c.shared);
    return error;
}

int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) {
    return condition_wait(c, m, nullptr);
}

int pthread_cond_clockwait(pthread_cond_t* c, pthread_mutex_t* m, clockid_t clock,
                           const timespec* time) {
    const int error = deadline(clock, time);
    if (error)
        return error;
    const auto absolute = clamped(time);
    return condition_wait(c, m, &absolute, clock);
}

int pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const timespec* time) {
    if (!c)
        return EINVAL;
    return pthread_cond_clockwait(c, m, object<Condition>(c).clock, time);
}

static int notify(pthread_cond_t* public_cond, bool broadcast) {
    if (!public_cond)
        return EINVAL;
    auto& c = object<Condition>(public_cond);
    c.lock.lock(c.shared);
    const int error = c.clock == destroyed ? EINVAL : 0;
    if (!error && c.shared) {
        if (c.waiters) {
            __atomic_add_fetch(&c.sequence, uint64_t(1), __ATOMIC_RELEASE);
            wake(low_word(&c.sequence), broadcast ? all : 1, true);
        }
    } else if (!error) {
        notify_private_locked(c, broadcast);
    }
    c.lock.unlock(c.shared);
    return error;
}

int pthread_cond_signal(pthread_cond_t* c) {
    return notify(c, false);
}

int pthread_cond_broadcast(pthread_cond_t* c) {
    return notify(c, true);
}

int pthread_once(pthread_once_t* once, void (*function)()) {
    if (!once || !function)
        return EINVAL;
    uint32_t value = load(once);
    for (;;) {
        if (value == 3)
            return 0;
        if (value == 0) {
            once_lock.lock();
            if (__atomic_compare_exchange_n(once, &value, 1, false, __ATOMIC_ACQUIRE,
                                            __ATOMIC_RELAXED)) {
                OnceFrame frame{once, initializing, &initializing, nullptr, active_once};
                if (active_once)
                    active_once->previous_active = &frame;
                active_once = initializing = &frame;
                once_lock.unlock();
                function();
                once_lock.lock();
                initializing = frame.previous;
                unlink_once(frame);
                const auto old = __atomic_exchange_n(once, 3, __ATOMIC_RELEASE);
                once_lock.unlock();
                if (old == 2)
                    wake(once, all);
                return 0;
            }
            once_lock.unlock();
            continue;
        }
        if (value > 3)
            return EINVAL;
        if (value == 1 && !__atomic_compare_exchange_n(once, &value, 2, false, __ATOMIC_RELAXED,
                                                       __ATOMIC_RELAXED))
            continue;
        brief_wait(once, 2);
        park(once, 2);
        value = load(once);
    }
}

void __tunix_once_abandon() {
    // pthread_exit cannot return through stack frames, but they remain mapped
    // here. Reset nested initializers before TLS destructors run; no cancellation
    // or C++ unwinding support is implied.
    while (initializing) {
        once_lock.lock();
        auto* frame = initializing;
        auto* once = frame->once;
        initializing = frame->previous;
        unlink_once(*frame);
        const auto old = __atomic_exchange_n(once, 0, __ATOMIC_RELEASE);
        once_lock.unlock();
        if (old == 2)
            wake(once, all);
    }
}

void __tunix_sync_prefork() {
    once_lock.lock();
}

void __tunix_sync_postfork(long result) {
    if (result == 0) {
        // The child has its own kernel registration. In particular it cannot
        // repair mutexes still owned by its parent in a shared mapping.
        robust_thread = {};
        for (auto* frame = active_once; frame;) {
            auto* next = frame->next_active;
            if (frame->owner != &initializing) {
                __atomic_store_n(frame->once, 0, __ATOMIC_RELEASE);
                unlink_once(*frame);
            }
            frame = next;
        }
        // The only remaining thread owns any surviving initializer frames.
        once_lock.state = 0;
    } else {
        once_lock.unlock();
    }
}

void __tunix_robust_startup(uintptr_t address) {
    try_robust_unlock = reinterpret_cast<TryRobustUnlock>(address);
}

#define ATTR_INIT(name, type, tag)                                                                 \
    int pthread_##name##attr_init(type* a) {                                                       \
        if (!a)                                                                                    \
            return EINVAL;                                                                         \
        *a = {};                                                                                   \
        object<Attribute>(a).magic = tag;                                                          \
        return 0;                                                                                  \
    }                                                                                              \
    int pthread_##name##attr_destroy(type* a) {                                                    \
        if (!a || object<Attribute>(a).magic != tag)                                               \
            return EINVAL;                                                                         \
        *a = {};                                                                                   \
        return 0;                                                                                  \
    }                                                                                              \
    int pthread_##name##attr_setpshared(type* a, int value) {                                      \
        if (!a || object<Attribute>(a).magic != tag)                                               \
            return EINVAL;                                                                         \
        if (value != PTHREAD_PROCESS_PRIVATE && value != PTHREAD_PROCESS_SHARED)                   \
            return EINVAL;                                                                         \
        object<Attribute>(a).shared = value;                                                       \
        return 0;                                                                                  \
    }                                                                                              \
    int pthread_##name##attr_getpshared(const type* a, int* out) {                                 \
        if (!a || !out || object<const Attribute>(a).magic != tag)                                 \
            return EINVAL;                                                                         \
        *out = object<const Attribute>(a).shared;                                                  \
        return 0;                                                                                  \
    }
ATTR_INIT(mutex, pthread_mutexattr_t, mutex_attr)
ATTR_INIT(cond, pthread_condattr_t, cond_attr)
ATTR_INIT(rwlock, pthread_rwlockattr_t, rw_attr)
#undef ATTR_INIT

int pthread_mutexattr_settype(pthread_mutexattr_t* a, int value) {
    if (!a || object<Attribute>(a).magic != mutex_attr || value < 0 || value > 2)
        return EINVAL;
    auto& type = object<Attribute>(a).option;
    type = (type & ~TU_PMUTEX_TYPE) | value;
    return 0;
}

int pthread_mutexattr_gettype(const pthread_mutexattr_t* a, int* out) {
    if (!a || !out || object<const Attribute>(a).magic != mutex_attr)
        return EINVAL;
    *out = object<const Attribute>(a).option & TU_PMUTEX_TYPE;
    return 0;
}

int pthread_mutexattr_setrobust(pthread_mutexattr_t* a, int value) {
    if (!a || object<Attribute>(a).magic != mutex_attr)
        return EINVAL;
    if (value != PTHREAD_MUTEX_STALLED && value != PTHREAD_MUTEX_ROBUST)
        return EINVAL;
    auto& type = object<Attribute>(a).option;
    type = (type & ~robust_attribute) | (value == PTHREAD_MUTEX_ROBUST ? robust_attribute : 0);
    return 0;
}

int pthread_mutexattr_getrobust(const pthread_mutexattr_t* a, int* out) {
    if (!a || !out || object<const Attribute>(a).magic != mutex_attr)
        return EINVAL;
    *out = object<const Attribute>(a).option & robust_attribute ? PTHREAD_MUTEX_ROBUST
                                                                : PTHREAD_MUTEX_STALLED;
    return 0;
}

int pthread_mutexattr_setprotocol(pthread_mutexattr_t* a, int value) {
    if (!a || object<Attribute>(a).magic != mutex_attr)
        return EINVAL;
    if (value != PTHREAD_PRIO_NONE && value != PTHREAD_PRIO_PROTECT &&
        value != PTHREAD_PRIO_INHERIT)
        return EINVAL;
    if (value != PTHREAD_PRIO_NONE &&
        tunix_syscall6(TU_THREAD_SCHEDULE, TU_SCHED_MAX, SCHED_FIFO, 0, 0, 0, 0) < 0)
        return ENOTSUP;
    auto& option = object<Attribute>(a).option;
    option = (option & ~protocol_mask) | (unsigned(value) << protocol_shift);
    return 0;
}

int pthread_mutexattr_getprotocol(const pthread_mutexattr_t* a, int* out) {
    if (!a || !out || object<const Attribute>(a).magic != mutex_attr)
        return EINVAL;
    *out = int((unsigned(object<const Attribute>(a).option) & protocol_mask) >> protocol_shift);
    return 0;
}

int pthread_mutexattr_setprioceiling(pthread_mutexattr_t* a, int priority) {
    if (!a || object<Attribute>(a).magic != mutex_attr || priority < TU_SCHED_RT_MIN ||
        priority > TU_SCHED_RT_MAX)
        return EINVAL;
    auto& option = object<Attribute>(a).option;
    option = (option & ~ceiling_mask) | (unsigned(priority) << ceiling_shift);
    return 0;
}

int pthread_mutexattr_getprioceiling(const pthread_mutexattr_t* a, int* priority) {
    if (!a || !priority || object<const Attribute>(a).magic != mutex_attr)
        return EINVAL;
    *priority = int(attr_ceiling(object<const Attribute>(a)));
    return 0;
}

int pthread_condattr_setclock(pthread_condattr_t* a, clockid_t clock) {
    if (!a || object<Attribute>(a).magic != cond_attr)
        return EINVAL;
    if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME)
        return EINVAL;
    object<Attribute>(a).option = clock;
    return 0;
}

int pthread_condattr_getclock(const pthread_condattr_t* a, clockid_t* out) {
    if (!a || !out || object<const Attribute>(a).magic != cond_attr)
        return EINVAL;
    *out = object<const Attribute>(a).option;
    return 0;
}

int sem_init(sem_t* s, int shared, unsigned value) {
    if (!s || value > SEM_VALUE_MAX)
        return sem_result(EINVAL);
    *s = {};
    object<Semaphore>(s).state = value;
    object<Semaphore>(s).shared = shared != 0;
    return 0;
}

int sem_destroy(sem_t* public_sem) {
    if (!public_sem)
        return sem_result(EINVAL);
    auto& s = object<Semaphore>(public_sem);
    if (s.dead)
        return sem_result(EINVAL);
    if (__atomic_load_n(&s.state, __ATOMIC_RELAXED) >> 32)
        return sem_result(EBUSY);
    s.dead = 1;
    return 0;
}

int sem_wait(sem_t* s) {
    return sem_result(semaphore_wait(s, false, nullptr));
}

int sem_trywait(sem_t* s) {
    return sem_result(semaphore_wait(s, true, nullptr));
}

int sem_clockwait(sem_t* s, clockid_t clock, const timespec* time) {
    const int error = deadline(clock, time);
    if (error)
        return sem_result(error);
    const auto absolute = clamped(time);
    return sem_result(semaphore_wait(s, false, &absolute, clock));
}

int sem_timedwait(sem_t* s, const timespec* time) {
    return sem_clockwait(s, CLOCK_REALTIME, time);
}

int sem_post(sem_t* public_sem) {
    if (!public_sem)
        return sem_result(EINVAL);
    auto& s = object<Semaphore>(public_sem);
    if (s.dead)
        return sem_result(EINVAL);
    uint64_t value = __atomic_load_n(&s.state, __ATOMIC_RELAXED);
    do {
        if (uint32_t(value) == SEM_VALUE_MAX)
            return sem_result(EOVERFLOW);
    } while (!__atomic_compare_exchange_n(&s.state, &value, value + 1, false, __ATOMIC_RELEASE,
                                          __ATOMIC_RELAXED));
    if (value >> 32)
        wake(low_word(&s.state), 1, s.shared);
    return 0;
}

int sem_getvalue(sem_t* s, int* out) {
    if (!s || !out || object<Semaphore>(s).dead)
        return sem_result(EINVAL);
    *out = uint32_t(__atomic_load_n(&object<Semaphore>(s).state, __ATOMIC_RELAXED));
    return 0;
}

int pthread_rwlock_init(pthread_rwlock_t* r, const pthread_rwlockattr_t* a) {
    if (!r || (a && object<const Attribute>(a).magic != rw_attr))
        return EINVAL;
    *r = {};
    object<Rwlock>(r).shared = a ? object<const Attribute>(a).shared : 0;
    return 0;
}

int pthread_rwlock_destroy(pthread_rwlock_t* public_rw) {
    if (!public_rw)
        return EINVAL;
    auto& r = object<Rwlock>(public_rw);
    if (r.dead)
        return EINVAL;
    if (__atomic_load_n(&r.state, __ATOMIC_RELAXED))
        return EBUSY;
    r.dead = 1;
    return 0;
}

int pthread_rwlock_rdlock(pthread_rwlock_t* r) {
    return rw_acquire(r, false, false, nullptr);
}

int pthread_rwlock_wrlock(pthread_rwlock_t* r) {
    return rw_acquire(r, true, false, nullptr);
}

int pthread_rwlock_tryrdlock(pthread_rwlock_t* r) {
    return rw_acquire(r, false, true, nullptr);
}

int pthread_rwlock_trywrlock(pthread_rwlock_t* r) {
    return rw_acquire(r, true, true, nullptr);
}

int pthread_rwlock_clockrdlock(pthread_rwlock_t* r, clockid_t clock, const timespec* time) {
    const int error = deadline(clock, time);
    if (error)
        return error;
    const auto absolute = clamped(time);
    return rw_acquire(r, false, false, &absolute, clock);
}

int pthread_rwlock_clockwrlock(pthread_rwlock_t* r, clockid_t clock, const timespec* time) {
    const int error = deadline(clock, time);
    if (error)
        return error;
    const auto absolute = clamped(time);
    return rw_acquire(r, true, false, &absolute, clock);
}

int pthread_rwlock_timedrdlock(pthread_rwlock_t* r, const timespec* time) {
    return pthread_rwlock_clockrdlock(r, CLOCK_REALTIME, time);
}

int pthread_rwlock_timedwrlock(pthread_rwlock_t* r, const timespec* time) {
    return pthread_rwlock_clockwrlock(r, CLOCK_REALTIME, time);
}

int pthread_rwlock_unlock(pthread_rwlock_t* public_rw) {
    if (!public_rw)
        return EINVAL;
    auto& r = object<Rwlock>(public_rw);
    if (r.dead)
        return EINVAL;
    uint64_t value = __atomic_load_n(&r.state, __ATOMIC_RELAXED);
    if (uint32_t(value) == exclusive) {
        const auto self = identity(r.shared);
        if (!self || __atomic_load_n(&r.owner, __ATOMIC_RELAXED) != self)
            return EPERM;
        __atomic_store_n(&r.owner, 0, __ATOMIC_RELAXED);
        value = __atomic_fetch_sub(&r.state, uint64_t(exclusive), __ATOMIC_RELEASE);
    } else {
        if (!uint32_t(value))
            return EPERM;
        value = __atomic_fetch_sub(&r.state, 1, __ATOMIC_RELEASE);
        if (uint32_t(value) != 1)
            return 0;
    }
    // Reader preference allows recursive read acquisition. Continuous readers
    // may starve writers; wake all on phase completion because either class may
    // be at the futex queue head. No FIFO/fair scheduling promise is made.
    if (value >> 32)
        wake(low_word(&r.state), all, r.shared);
    return 0;
}
}

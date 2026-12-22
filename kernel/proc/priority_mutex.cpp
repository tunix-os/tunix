// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "priority_inheritance.hpp"
#include <kernel/user_deadline.hpp>
#include <kernel/heap.hpp>
#include <new>
#include <tunix/priority_mutex.h>

namespace kernel::user {
namespace {
constexpr unsigned type_normal = 0, type_errorcheck = 1, type_recursive = 2;

struct Key {
    FutexKey value;

    ~Key() {
        release_futex_key(value);
    }
};

struct HeldLock {
    Key key;
    ObjectNode index;
    thread::PrioritySource boost;
    inheritance::Mutex* inherited = nullptr;
    task_resource::Ticket charge;
    unsigned depth = 1;
    bool robust = false;
    bool boosted = false;
};

void dispose(HeldLock* held) {
    held->~HeldLock();
    memory::deallocate(held);
}

unsigned ceiling(uint64_t word) {
    return unsigned((word & TU_PMUTEX_CEILING) >> TU_PMUTEX_CEILING_SHIFT);
}

HeldLock* owned(Task& task, const FutexKey& key) {
    const auto* entry = task.priority_locks.find(inheritance::identity(key));
    return entry ? static_cast<HeldLock*>(entry->object) : nullptr;
}

bool valid_state(uint64_t word, bool inherits) {
    if (!(word & TU_ROBUST_TAG))
        return false;
    return inherits ? !ceiling(word)
                    : ceiling(word) >= TU_SCHED_RT_MIN && ceiling(word) <= TU_SCHED_RT_MAX;
}

long validate_lock(Task& task, uint64_t word, bool management, bool inherits) {
    if (!valid_state(word, inherits))
        return -TU_EINVAL;
    if (word & TU_ROBUST_BROKEN)
        return -TU_ENOTRECOVERABLE;
    if (management || inherits)
        return 0;
    thread::Scheduling base;
    if (const auto error = thread::get_scheduling(*task.thread, base))
        return error;
    return base.priority > ceiling(word) ? -TU_EINVAL : 0;
}

long occupied(Task& task, const FutexKey& key, uint64_t observed, unsigned operation,
              unsigned flags, uint64_t token) {
    if ((observed & TU_PMUTEX_OWNER) != token)
        return -TU_EBUSY;
    auto* held = owned(task, key);
    if (!held)
        return -TU_EBUSY;
    const auto type = flags & TU_PMUTEX_TYPE;
    if (type == type_errorcheck || (type == type_normal && operation == TU_PMUTEX_LOCK_FOR_UPDATE))
        return operation == TU_PMUTEX_TRYLOCK ? -TU_EBUSY : -TU_EDEADLK;
    if (type == type_normal)
        return -TU_EBUSY;
    if (held->depth == UINT32_MAX)
        return -TU_EOVERFLOW;
    return ++held->depth;
}

long lock(Task& task, unsigned operation, uintptr_t address, unsigned flags, uint64_t hinted,
          uint64_t token, inheritance::Waiter* waiter = nullptr) {
    auto& space = *task.process->space;
    const bool private_key = !(flags & TU_PMUTEX_SHARED);
    const bool management = operation == TU_PMUTEX_LOCK_FOR_UPDATE;
    const bool inherits = flags & TU_PMUTEX_INHERIT;
    if (hinted & TU_PMUTEX_OWNER) {
        // The contended path does not allocate a held-lock record.
        Key lease;
        uint64_t observed;
        if (!acquire_futex_key(space, address, private_key, lease.value, observed, true))
            return -TU_EFAULT;
        if (const auto error = validate_lock(task, observed, management, inherits))
            return error;
        return observed & TU_PMUTEX_OWNER
                   ? occupied(task, lease.value, observed, operation, flags, token)
                   : -TU_EAGAIN;
    }
    // Charge the record and its residency obligation. Preparation can fault,
    // allocate or fail while the shared word still has no new owner.
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(HeldLock) + 4096) != task_resource::Error::none)
        return -TU_ENOMEM;
    auto* storage = memory::allocate(sizeof(HeldLock), alignof(HeldLock));
    if (!storage)
        return -TU_ENOMEM;
    auto* held = new (storage) HeldLock{};
    charge.commit();
    held->charge = static_cast<task_resource::Ticket&&>(charge);
    held->robust = flags & TU_PMUTEX_ROBUST;
    held->boosted = !management;
    uint64_t observed = 0;
    long result = -TU_EFAULT;
    if (acquire_futex_key(space, address, private_key, held->key.value, observed, true)) {
        result = validate_lock(task, observed, management, inherits);
        if (!result && waiter &&
            (inheritance::identity(held->key.value) != inheritance::identity(*waiter->futex.key) ||
             __atomic_load_n(&waiter->futex.key->invalidated, __ATOMIC_ACQUIRE)))
            result = -TU_EFAULT;
        if (result) {
            dispose(held);
            return result;
        }
        if (observed & TU_PMUTEX_OWNER)
            result = occupied(task, held->key.value, observed, operation, flags, token);
        else if (owned(task, held->key.value))
            result = -TU_EINVAL; // A damaged word cannot supersede a live lease.
        else {
            auto* prepared = inherits && !waiter ? inheritance::prepare() : nullptr;
            if (inherits && !waiter && !prepared) {
                dispose(held);
                return -TU_ENOMEM;
            }

            struct Commit {
                Task& task;
                HeldLock& held;
                unsigned priority;
                inheritance::Mutex*& prepared;
                inheritance::Waiter* waiter;
                bool inherits, refused = false;
            } commit{task, *held, management ? 0 : ceiling(observed), prepared, waiter, inherits};

            auto expected = observed;
            const FutexTransition transition{
                &commit,
                [](void* pointer) {
                    auto& c = *static_cast<Commit*>(pointer);
                    auto& key = c.held.key.value;
                    if (!c.task.priority_locks.insert(c.held.index, inheritance::identity(key),
                                                     &c.held))
                        debug::panic("priority-mutex", "duplicate acquisition");
                    if (c.inherits)
                        c.held.inherited = &inheritance::acquire(key, c.prepared, c.task,
                                                                 c.held.boost, c.waiter);
                    else if (thread::update_priority(*c.task.thread, c.held.boost, c.priority))
                        debug::panic("priority-mutex", "acquisition publication failed");
                },
                inherits ? &inheritance::graph : nullptr,
                inherits ? +[](void* pointer) {
                    auto& c = *static_cast<Commit*>(pointer);
                    c.refused = !inheritance::can_acquire(c.held.key.value, c.waiter);
                    return !c.refused;
                } : nullptr,
            };
            const bool acquired = exchange_futex_word(space, held->key.value, expected,
                                                      observed | token, &transition);
            inheritance::dispose(prepared);
            if (acquired)
                return observed & TU_ROBUST_DIED ? -TU_EOWNERDEAD : 1;
            result = commit.refused ? -TU_EBUSY : expected != observed ? -TU_EAGAIN : -TU_EFAULT;
        }
    }
    dispose(held);
    return result;
}

long await_inheritance(Task& task, uintptr_t address, unsigned flags, uintptr_t timeout,
                       uint64_t token) {
    auto& space = *task.process->space;
    uint64_t deadline = UINT64_MAX;
    if (timeout) {
        tunix_timespec when{};
        if (!copy_from(space, &when, timeout, sizeof(when)))
            return -TU_EFAULT;
        if (!wait_deadline(when, 0, true, deadline))
            return -TU_EINVAL;
    }
    Key lease;
    uint64_t observed;
    if (!acquire_futex_key(space, address, !(flags & TU_PMUTEX_SHARED), lease.value, observed,
                           true))
        return -TU_EFAULT;
    if (const auto error = validate_lock(task, observed, false, true))
        return error;

    inheritance::Mutex* prepared = nullptr;
    inheritance::Waiter waiter(task, lease.value);
    futex_subscribe(waiter.futex); // Shared backing invalidation wakes this queue as well.
    long result;
    {
        LockedIrq guard(inheritance::graph);
        result = inheritance::enroll(waiter, prepared);
    }
    if (result == -TU_EAGAIN) {
        prepared = inheritance::prepare();
        if (!prepared)
            result = -TU_ENOMEM;
        else {
            LockedIrq guard(inheritance::graph);
            result = inheritance::enroll(waiter, prepared);
        }
    }
    inheritance::dispose(prepared);
    if (!result) {
        InterruptWait interruption(waiter.futex.queue);
        auto predicate = [](void* pointer) {
            const auto& w = *static_cast<inheritance::Waiter*>(pointer);
            return __atomic_load_n(&w.ready, __ATOMIC_ACQUIRE) ||
                   __atomic_load_n(&w.futex.key->invalidated, __ATOMIC_ACQUIRE);
        };
        for (;;) {
            if (__atomic_load_n(&lease.value.invalidated, __ATOMIC_ACQUIRE)) {
                result = -TU_EFAULT;
                break;
            }
            if (__atomic_load_n(&waiter.ready, __ATOMIC_ACQUIRE)) {
                result = lock(task, TU_PMUTEX_LOCK, address, flags, 0, token, &waiter);
                if (result != -TU_EAGAIN && result != -TU_EBUSY)
                    break;
                if (result == -TU_EBUSY) {
                    LockedIrq guard(inheritance::graph);
                    uint64_t word;
                    // A user store to an owned state is outside the mutex
                    // contract. Reject it instead of looping on a live turn.
                    if (__atomic_load_n(&waiter.ready, __ATOMIC_RELAXED) &&
                        (!load_futex_word(lease.value, word) || (word & TU_PMUTEX_OWNER))) {
                        result = -TU_EINVAL;
                        break;
                    }
                }
            }
            const auto event =
                timeout && (flags & TU_PMUTEX_REALTIME)
                    ? waiter.futex.queue.wait_realtime(predicate, &waiter, deadline, true)
                    : waiter.futex.queue.wait(predicate, &waiter, deadline, true);
            if (event == thread::WaitResult::timed_out) {
                result = -TU_ETIMEDOUT;
                break;
            }
            if (event != thread::WaitResult::ready) {
                result = event == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EINVAL;
                break;
            }
        }
        inheritance::Mutex* empty;
        {
            LockedIrq guard(inheritance::graph);
            empty = inheritance::withdraw(waiter);
        }
        inheritance::dispose(empty);
    }
    futex_unsubscribe(waiter.futex);
    return result;
}

inheritance::Mutex* withdraw(Task& task, HeldLock& held, bool available) {
    if (!task.priority_locks.remove(held.index))
        debug::panic("priority-mutex", "missing ownership record");
    if (held.inherited)
        return inheritance::release(*held.inherited, available);
    if (thread::update_priority(*task.thread, held.boost, 0))
        debug::panic("priority-mutex", "ownership withdrawal failed");
    return nullptr;
}

long unlock(Task& task, unsigned operation, uintptr_t address, unsigned flags, uint64_t value,
            uint64_t token) {
    auto& space = *task.process->space;
    Key lease;
    const FutexKey* key = nullptr;
    HeldLock* held;
    uint64_t observed = 0;
    if (flags & TU_PMUTEX_SHARED) {
        // Accept unlock through another alias of the same shared object.
        if (!acquire_futex_key(space, address, false, lease.value, observed, true))
            return -TU_EFAULT;
        key = &lease.value;
        held = owned(task, *key);
    } else {
        // The held record already retains private backing and residency.
        FutexKey identity_key{};
        identity_key.space = &space;
        identity_key.address = address;
        held = owned(task, identity_key);
        if (held) {
            key = &held->key.value;
            if (!load_futex_word(*key, observed))
                return -TU_EFAULT;
        }
    }
    if (!held || (observed & TU_PMUTEX_OWNER) != token)
        return operation == TU_PMUTEX_CONSISTENT ? -TU_EINVAL : -TU_EPERM;
    if (bool(held->inherited) != bool(flags & TU_PMUTEX_INHERIT) ||
        !valid_state(observed, held->inherited))
        return -TU_EINVAL;
    if (operation == TU_PMUTEX_UNLOCK && held->depth > 1)
        return --held->depth;
    const bool set_ceiling = operation == TU_PMUTEX_SET_CEILING;
    const bool keep_owner = set_ceiling && held->depth > 1;
    for (;;) {
        uint64_t replacement;
        const bool consistent = operation == TU_PMUTEX_CONSISTENT;
        if (consistent) {
            if (!held->robust || !(observed & TU_ROBUST_DIED))
                return -TU_EINVAL;
            replacement = observed & ~TU_ROBUST_DIED;
        } else if (keep_owner) {
            replacement = (observed & ~TU_PMUTEX_CEILING) | (value << TU_PMUTEX_CEILING_SHIFT);
        } else {
            replacement = observed & (TU_ROBUST_TAG | TU_PMUTEX_CEILING | TU_ROBUST_WAITERS);
            if (observed & TU_ROBUST_DIED)
                replacement |= TU_ROBUST_BROKEN;
            if (set_ceiling)
                replacement =
                    (replacement & ~TU_PMUTEX_CEILING) | (value << TU_PMUTEX_CEILING_SHIFT);
        }

        struct Commit {
            Task& task;
            HeldLock& held;
            const FutexKey& key;
            unsigned wake_count;
            bool keep_owner;
            unsigned new_ceiling;
            inheritance::Mutex* empty = nullptr;
        } commit{task,
                 *held,
                 *key,
                 keep_owner || !(observed & TU_ROBUST_WAITERS) ? 0u
                 : replacement & TU_ROBUST_BROKEN              ? unsigned(INT32_MAX)
                                                               : 1u,
                 keep_owner,
                 unsigned(value)};

        auto expected = observed;
        const auto release = +[](void* pointer) {
            auto& c = *static_cast<Commit*>(pointer);
            if (c.keep_owner) {
                --c.held.depth;
                if (c.held.boosted &&
                    thread::update_priority(*c.task.thread, c.held.boost, c.new_ceiling))
                    debug::panic("priority-mutex", "recursive ceiling update failed");
                return;
            }
            c.empty = withdraw(c.task, c.held, true);
            if (!c.held.inherited && c.wake_count)
                futex_wake_key(c.key, c.wake_count);
        };
        const FutexTransition transition{&commit, release,
                                         held->inherited ? &inheritance::graph : nullptr};
        if (exchange_futex_word(space, *key, expected, replacement,
                                consistent ? nullptr : &transition)) {
            inheritance::dispose(commit.empty);
            const auto depth = keep_owner ? held->depth : 0;
            if (!consistent && !keep_owner)
                dispose(held);
            return set_ceiling
                       ? long((uint64_t(depth) << TU_PMUTEX_RESULT_SHIFT) | ceiling(observed))
                       : 0;
        }
        if (expected != (observed ^ TU_ROBUST_WAITERS))
            return -TU_EFAULT;
        observed = expected;
    }
}
}

long priority_mutex(Task& task, uint64_t operation, uintptr_t address, uint64_t flags,
                    uint64_t value, uintptr_t timeout) {
    if (!TUNIX_SCHED_EEVDF)
        return -TU_ENOTSUP;
    constexpr unsigned known = TU_PMUTEX_TYPE | TU_PMUTEX_SHARED | TU_PMUTEX_PROTECT |
                               TU_PMUTEX_ROBUST | TU_PMUTEX_INHERIT | TU_PMUTEX_REALTIME;
    const bool inherits = flags & TU_PMUTEX_INHERIT;
    if (operation > TU_PMUTEX_WAIT_INHERIT || (address & 7) || (flags & ~uint64_t(known)) ||
        inherits == bool(flags & TU_PMUTEX_PROTECT) || (flags & TU_PMUTEX_TYPE) > type_recursive ||
        (operation == TU_PMUTEX_WAIT_INHERIT && (!inherits || value)) ||
        (operation != TU_PMUTEX_WAIT_INHERIT && (timeout || (flags & TU_PMUTEX_REALTIME))) ||
        (inherits &&
         (operation == TU_PMUTEX_SET_CEILING || operation == TU_PMUTEX_LOCK_FOR_UPDATE)))
        return -TU_EINVAL;
    const auto token = thread::id(*task.thread).value;
    if (!token || token > TU_PMUTEX_OWNER)
        return -TU_EOVERFLOW;
    if (operation == TU_PMUTEX_SET_CEILING && (value < TU_SCHED_RT_MIN || value > TU_SCHED_RT_MAX))
        return -TU_EINVAL;
    if (operation == TU_PMUTEX_WAIT_INHERIT)
        return await_inheritance(task, address, unsigned(flags), timeout, token);
    if (!inherits &&
        (operation == TU_PMUTEX_LOCK || operation == TU_PMUTEX_TRYLOCK ||
         operation == TU_PMUTEX_LOCK_FOR_UPDATE || operation == TU_PMUTEX_SET_CEILING)) {
        if (!may_administer_machine(*task.process))
            return -TU_EPERM;
    }
    if (operation == TU_PMUTEX_LOCK || operation == TU_PMUTEX_TRYLOCK ||
        operation == TU_PMUTEX_LOCK_FOR_UPDATE)
        return lock(task, unsigned(operation), address, unsigned(flags), value, token);
    return unlock(task, unsigned(operation), address, unsigned(flags), value, token);
}

void retire_priority_mutexes(Task& task) {
    if (__atomic_load_n(&task.priority_waiter, __ATOMIC_ACQUIRE))
        debug::panic("priority-mutex", "retiring with a waiter linked");
    while (auto* next = task.priority_locks.lower_bound(0)) {
        auto* held = static_cast<HeldLock*>(next->object);
        auto& key = held->key.value;

        struct Commit {
            Task& task;
            HeldLock& held;
            inheritance::Mutex* empty = nullptr;
        } commit{task, *held};

        bool recovered = false;
        if (held->robust) {
            const auto token = thread::id(*task.thread).value;
            uint64_t observed = TU_ROBUST_TAG | token;
            while ((observed & TU_PMUTEX_OWNER) == token) {
                const auto replacement = (observed & ~TU_PMUTEX_OWNER) | TU_ROBUST_DIED;
                auto expected = observed;
                const FutexTransition transition{
                    &commit,
                    [](void* pointer) {
                        auto& c = *static_cast<Commit*>(pointer);
                        c.empty = withdraw(c.task, c.held, true);
                    },
                    held->inherited ? &inheritance::graph : nullptr,
                };
                if (exchange_futex_word(*key.space, key, expected, replacement, &transition)) {
                    if (!held->inherited)
                        futex_wake_key(key, INT32_MAX);
                    recovered = true;
                    break;
                }
                if (expected == observed)
                    break;
                observed = expected;
            }
        }
        if (!recovered) {
            if (held->inherited) {
                LockedIrq guard(inheritance::graph);
                commit.empty = withdraw(task, *held, false);
            } else
                withdraw(task, *held, false);
        }
        inheritance::dispose(commit.empty);
        dispose(held);
    }
}

}

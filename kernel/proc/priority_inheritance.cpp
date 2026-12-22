// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "priority_inheritance.hpp"
#include <kernel/heap.hpp>
#include <new>
#include <tunix/priority_mutex.h>

namespace kernel::user::inheritance {
namespace {
using Rank = unsigned __int128;
ObjectIndex locks;

Mutex* find(const FutexKey& key) {
    const auto* node = locks.find(identity(key));
    return node ? static_cast<Mutex*>(node->object) : nullptr;
}

Mutex& publish(const FutexKey& key, Mutex*& prepared) {
    if (auto* existing = find(key))
        return *existing;
    auto* mutex = prepared;
    if (!mutex || !locks.insert(mutex->index, identity(key), mutex))
        debug::panic("priority-mutex", "missing inheritance reservation");
    prepared = nullptr;
    return *mutex;
}

Waiter* first(const Mutex& mutex) {
    const auto* node = mutex.waiters.lower_bound(0);
    return node ? static_cast<Waiter*>(node->object) : nullptr;
}

unsigned priority(const Waiter& waiter) {
    return TU_SCHED_RT_MAX - unsigned(waiter.rank.key >> 64);
}

void insert(Mutex& mutex, Waiter& waiter, unsigned priority) {
    const Rank rank = Rank(TU_SCHED_RT_MAX - priority) << 64 | waiter.arrival;
    if (!mutex.waiters.insert(waiter.rank, rank, &waiter))
        debug::panic("priority-mutex", "duplicate waiter");
}

Mutex* detach_empty(Mutex& mutex) {
    if (mutex.owner || mutex.waiters.count())
        return nullptr;
    if (!locks.remove(mutex.index))
        debug::panic("priority-mutex", "missing inheritance record");
    return &mutex;
}

void remove(Waiter& waiter) {
    auto& mutex = *waiter.mutex;
    if (!mutex.waiters.remove(waiter.rank))
        debug::panic("priority-mutex", "missing waiter");
    __atomic_store_n(&waiter.task.priority_waiter, static_cast<Waiter*>(nullptr), __ATOMIC_RELEASE);
    waiter.mutex = nullptr;
    if (!mutex.waiters.count())
        mutex.next_arrival = 1;
}

bool update_rank(Waiter& waiter, unsigned rank) {
    if (priority(waiter) == rank)
        return false;
    auto& mutex = *waiter.mutex;
    if (!mutex.waiters.remove(waiter.rank))
        debug::panic("priority-mutex", "missing reprioritized waiter");
    insert(mutex, waiter, rank);
    return true;
}

// A task can block on one lock. Admission rejects cycles, so changing the
// top waiter only walks its owner chain. Equal-priority waiters keep arrival
// order. Wake at most one candidate when ownership becomes available.
void refresh(Mutex* mutex) {
    while (mutex) {
        auto* top = first(*mutex);
        auto* next = mutex->available ? top : nullptr;
        if (mutex->selected != next) {
            if (mutex->selected)
                __atomic_store_n(&mutex->selected->ready, false, __ATOMIC_RELEASE);
            mutex->selected = next;
            if (next) {
                __atomic_store_n(&next->ready, true, __ATOMIC_RELEASE);
                next->futex.queue.wake_one();
            }
        }
        if (!mutex->owner)
            return;
        auto& owner = *mutex->owner;
        const auto changed =
            thread::update_priority(*owner.thread, *mutex->donation, top ? priority(*top) : 0);
        if (changed == -TU_ESRCH)
            return; // Off-stack retirement withdraws the existing source.
        if (changed)
            debug::panic("priority-mutex", "priority donation publication failed");
        auto* parent = __atomic_load_n(&owner.priority_waiter, __ATOMIC_RELAXED);
        if (!parent || !update_rank(*parent, thread::effective_priority(*owner.thread)))
            return;
        mutex = parent->mutex;
    }
}
}

SpinLock graph;

unsigned __int128 identity(const FutexKey& key) {
    const auto owner = key.object ? uintptr_t(key.object) : uintptr_t(key.space);
    return Rank(owner) << 64 | (key.object ? key.offset : key.address);
}

Mutex* prepare() {
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(Mutex)) != task_resource::Error::none)
        return nullptr;
    auto* memory = memory::allocate(sizeof(Mutex), alignof(Mutex));
    if (!memory)
        return nullptr;
    auto* mutex = new (memory) Mutex{};
    charge.commit();
    mutex->charge = static_cast<task_resource::Ticket&&>(charge);
    return mutex;
}

void dispose(Mutex* mutex) {
    if (mutex) {
        mutex->~Mutex();
        memory::deallocate(mutex);
    }
}

bool can_acquire(const FutexKey& key, const Waiter* waiter) {
    auto* mutex = find(key);
    if (waiter)
        return mutex && !mutex->owner && mutex->selected == waiter;
    return !mutex || (!mutex->owner && !mutex->waiters.count());
}

Mutex& acquire(const FutexKey& key, Mutex*& prepared, Task& task, thread::PrioritySource& donation,
               Waiter* waiter) {
    auto& mutex = publish(key, prepared);
    if (waiter)
        remove(*waiter);
    mutex.owner = &task;
    mutex.donation = &donation;
    mutex.available = false;
    refresh(&mutex);
    return mutex;
}

Mutex* release(Mutex& mutex, bool available) {
    auto& owner = *mutex.owner;
    if (thread::update_priority(*owner.thread, *mutex.donation, 0))
        debug::panic("priority-mutex", "donation withdrawal failed");
    mutex.owner = nullptr;
    mutex.donation = nullptr;
    mutex.available = available;
    refresh(&mutex);
    return detach_empty(mutex);
}

long enroll(Waiter& waiter, Mutex*& prepared) {
    const auto& key = *waiter.futex.key;
    auto* existing = find(key);
    if (!existing && !prepared)
        return -TU_EAGAIN; // Prepare storage outside the graph lock if needed.
    if (existing) {
        for (auto* link = existing; link && link->owner;) {
            if (link->owner == &waiter.task)
                return -TU_EDEADLK;
            const auto* edge = __atomic_load_n(&link->owner->priority_waiter, __ATOMIC_RELAXED);
            link = edge ? edge->mutex : nullptr;
        }
        if (existing->next_arrival == UINT64_MAX)
            return -TU_EOVERFLOW;
    }
    uint64_t word;
    if (!load_futex_word(key, word))
        return -TU_EFAULT;
    if (!(word & TU_ROBUST_TAG) || (word & TU_PMUTEX_CEILING))
        return -TU_EINVAL;
    if (word & TU_ROBUST_BROKEN)
        return -TU_ENOTRECOVERABLE;
    auto& mutex = publish(key, prepared);
    mutex.available = !(word & TU_PMUTEX_OWNER) && !mutex.owner;
    waiter.mutex = &mutex;
    waiter.arrival = mutex.next_arrival++;
    // Publish the edge before sampling priority. A concurrent scheduling
    // update can refresh it after dropping the scheduler thread lock.
    __atomic_store_n(&waiter.task.priority_waiter, &waiter, __ATOMIC_RELEASE);
    insert(mutex, waiter, thread::effective_priority(*waiter.task.thread));
    refresh(&mutex);
    return 0;
}

Mutex* withdraw(Waiter& waiter) {
    auto* mutex = waiter.mutex;
    if (!mutex)
        return nullptr;
    remove(waiter);
    refresh(mutex);
    return detach_empty(*mutex);
}

void reprioritize(Task& task) {
    if (!__atomic_load_n(&task.priority_waiter, __ATOMIC_ACQUIRE))
        return;
    LockedIrq guard(graph);
    auto* waiter = __atomic_load_n(&task.priority_waiter, __ATOMIC_RELAXED);
    if (waiter && update_rank(*waiter, thread::effective_priority(*task.thread)))
        refresh(waiter->mutex);
}

}

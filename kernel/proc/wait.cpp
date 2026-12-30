// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#include <kernel/preempt.hpp>
#include <kernel/clock.hpp>

namespace kernel::thread {

// Wake one waiter in the timer IRQ on its pinned CPU. The callback returns
// before that CPU can dispatch the waiter and retire the timer.
void Thread::wake(void* pointer) {
    auto& t = *static_cast<Thread*>(pointer);
    auto* queue = t.wait_queue; // Owner CPU, migration pinned until cancellation.
    if (!queue)
        return;
    LockedIrq guard(queue->lock_);
    if (t.waiting)
        queue->wake(t, WaitResult::timed_out);
}

void WaitQueue::remove(Thread& t) {
    if (!t.waiting || t.wait_queue != this)
        debug::panic("wait", "missing waiter");
    if (t.wait_previous)
        t.wait_previous->wait_next = t.wait_next;
    else
        head_ = t.wait_next;
    if (t.wait_next)
        t.wait_next->wait_previous = t.wait_previous;
    else
        tail_ = t.wait_previous;
    t.wait_next = t.wait_previous = nullptr;
    t.waiting = false;
}

// The queue lock is already held. Remove membership before taking the
// thread lock, preserving queue -> thread -> run-queue lock ordering.
void WaitQueue::wake(Thread& t, WaitResult result, sched::WakeTicket ticket,
                     WakePlacement placement) {
    remove(t);
    LockedIrq guard(t.lock);
    t.wait_result = result;
    t.wake_ticket = ticket;
    wake_locked(t, placement);
}

void WaitQueue::wake_one(WakePlacement placement) {
    LockedIrq guard(lock_);
    if (head_)
        wake(*head_, WaitResult::ready, {}, placement);
}

void WaitQueue::wake_all(WakePlacement placement) {
    LockedIrq guard(lock_);
    // A single parked peer can accept a handoff. Never fan out placement
    // searches for a broadcast, or change which waiters are notified.
    if (head_ != tail_)
        placement = WakePlacement::ordinary;
    while (head_)
        wake(*head_, WaitResult::ready, {}, placement);
}

void WaitQueue::wake_latency_sensitive(sched::WakeSource& source, uint64_t event_owner) {
    LockedIrq guard(lock_);
    while (head_) {
        sched::WakeTicket ticket;
        const auto& enrolled = head_->wake_enrollment;
        if (event_owner && enrolled.source == &source && enrolled.owner == event_owner) {
            const auto expires = source.admit(event_owner, clock::now());
            event_owner = 0;
            if (expires)
                ticket = {enrolled, expires};
        }
        wake(*head_, WaitResult::ready, ticket);
    }
}

void WaitQueue::recheck(Thread& thread) {
    LockedIrq guard(lock_);
    LockedIrq member(thread.lock);
    if (thread.wait_queue != this || !thread.waiting)
        return;
    remove(thread);
    thread.wait_result = WaitResult::ready;
    wake_locked(thread, WakePlacement::ordinary);
}

// Checking the predicate and publishing the waiter share one queue lock.
// This closes the lost-wakeup window between checking and going to sleep.
WaitResult WaitQueue::wait(Predicate predicate, void* context, uint64_t deadline,
                           bool interruptible, bool* parked, sched::WakeEnrollment enrollment) {
    if (!predicate || !preempt::can_block())
        return WaitResult::invalid;

    auto* t = current();
    for (;;) {
        const auto flags = x86::irq_save();
        lock_.lock();
        if (interruptible && __atomic_load_n(&t->interrupt_requested, __ATOMIC_ACQUIRE)) {
            lock_.unlock();
            x86::irq_restore(flags);
            return WaitResult::interrupted;
        }
        if (predicate(context)) {
            lock_.unlock();
            x86::irq_restore(flags);
            return WaitResult::ready;
        }
        if (deadline != UINT64_MAX && clock::now() >= deadline) {
            lock_.unlock();
            x86::irq_restore(flags);
            return WaitResult::timed_out;
        }

        // Publish sleeping state and timer ownership before releasing locks.
        // IF remains clear until the thread has switched off its active stack.
        t->lock.lock();
        __atomic_add_fetch(&t->migration_pins, 1u, __ATOMIC_RELAXED);
        t->wait_queue = this;
        t->waiting = true;
        t->wake_pending = false;
        t->wake_enrollment = enrollment;
        t->wait_result = WaitResult::invalid;
        __atomic_store_n(&t->state, State::sleeping, __ATOMIC_RELEASE);
        t->wait_next = nullptr;
        t->wait_previous = tail_;
        if (tail_)
            tail_->wait_next = t;
        else
            head_ = t;
        tail_ = t;

        const bool timed = deadline != UINT64_MAX;
        t->timed_park = timed;
        t->wait_pin_released = false;
        if (timed && !timer::arm(t->sleeper, deadline)) {
            remove(*t);
            __atomic_store_n(&t->state, State::running, __ATOMIC_RELEASE);
            t->wait_queue = nullptr;
            t->wake_enrollment = {};
            __atomic_sub_fetch(&t->migration_pins, 1u, __ATOMIC_RELAXED);
            t->lock.unlock();
            lock_.unlock();
            x86::irq_restore(flags);
            return WaitResult::invalid;
        }

        t->lock.unlock();
        lock_.unlock();
        // IRQs remain masked until after parking. A remote wake records intent
        // while on_cpu; the idle continuation alone publishes our saved stack.
        park_current();
        if (parked)
            *parked = true;
        x86::irq_restore(flags);

        // IRQ delivery and cancel are serialized on this CPU while the wait
        // owns the migration pin.
        if (timed && !timer::cancel(t->sleeper))
            debug::panic("wait", "timeout timer did not quiesce on its owner CPU");

        WaitResult result;
        {
            LockedIrq guard(t->lock);
            result = t->wait_result;
            t->wait_queue = nullptr;
            t->wake_enrollment = {};
            if (!t->wait_pin_released)
                __atomic_sub_fetch(&t->migration_pins, 1u, __ATOMIC_RELAXED);
            if (!t->affinity.contains(t->cpu.value))
                preempt::request();
        }
        if (result == WaitResult::timed_out)
            return result;
        // Conditions are rechecked: wakeups need not transfer ownership.
    }
}

WaitResult Completion::wait(uint64_t deadline) {
    return queue_.wait(
        [](void* p) {
            return __atomic_load_n(&static_cast<Completion*>(p)->done_, __ATOMIC_ACQUIRE);
        },
        this, deadline);
}

// Release publication makes the producer's prior writes visible to waiters
// whose predicate observes done_ with acquire ordering.
void Completion::signal() {
    __atomic_store_n(&done_, true, __ATOMIC_RELEASE);
    queue_.wake_all();
}

void Completion::reset() {
    __atomic_store_n(&done_, false, __ATOMIC_RELEASE);
}

static_assert(alignof(Thread) >= 2);

bool Mutex::try_lock() {
    if (!preempt::can_block())
        return false;
    const auto self = reinterpret_cast<uintptr_t>(current());
    uintptr_t expected = 0;
    if (__atomic_compare_exchange_n(&owner_, &expected, self, false, __ATOMIC_ACQUIRE,
                                    __ATOMIC_RELAXED))
        return true;
    // An ownerless contended mutex may be acquired while a woken thread
    // retries. Preserve the next wake obligation for any remaining sleepers.
    return expected == waiters &&
           __atomic_compare_exchange_n(&owner_, &expected, self | waiters, false, __ATOMIC_ACQUIRE,
                                       __ATOMIC_RELAXED);
}

bool Mutex::lock(uint64_t deadline) {
    if (try_lock())
        return true;
    if (!preempt::can_block())
        return false;
    if ((__atomic_load_n(&owner_, __ATOMIC_RELAXED) & ~waiters) ==
        reinterpret_cast<uintptr_t>(current()))
        debug::panic("mutex", "recursive mutex");

    // Set the waiter bit before parking, under the same queue lock as
    // slow unlock. Either fast unlock wins first and we retry acquisition,
    // or it sees the bit and waits for our registration. A wake only retries.
    return queue_.wait(
               [](void* p) {
                   auto& m = *static_cast<Mutex*>(p);
                   const auto self = reinterpret_cast<uintptr_t>(current());
                   auto old = __atomic_load_n(&m.owner_, __ATOMIC_RELAXED);
                   for (;;) {
                       const bool free = !(old & ~waiters);
                       if (!free && (old & waiters))
                           return false;
                       const auto next =
                           free ? self | (m.queue_.head_ ? waiters : 0) : old | waiters;
                       if (__atomic_compare_exchange_n(&m.owner_, &old, next, false,
                                                       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                           return free;
                   }
               },
               this, deadline) == WaitResult::ready;
}

void Mutex::unlock() {
    const auto self = reinterpret_cast<uintptr_t>(current());
    auto owner = self;
    if (self && __atomic_compare_exchange_n(&owner_, &owner, uintptr_t(0), false, __ATOMIC_RELEASE,
                                            __ATOMIC_RELAXED))
        return;
    if (!self || owner != (self | waiters))
        debug::panic("mutex", "unlock by non-owner");
    LockedIrq guard(queue_.lock_);
    auto* next = queue_.head_;
    // A timeout may have withdrawn the last registration. Only a second
    // waiter needs a later owner to come back through this slow path.
    __atomic_store_n(&owner_, next && next->wait_next ? waiters : 0, __ATOMIC_RELEASE);
    if (next)
        queue_.wake(*next, WaitResult::ready);
}

template <unsigned Stripes> bool StripedRwLock<Stripes>::lock_shared(unsigned& token) {
    return lock_shared_impl(token, false);
}

template <unsigned Stripes>
bool StripedRwLock<Stripes>::lock_shared_impl(unsigned& token, bool fixed) {
    if (!preempt::can_block() || (fixed && token >= Stripes))
        return false;
    bool retry = false;
    {
        x86::IrqGuard pin;
        if (!__atomic_load_n(&blocked_, __ATOMIC_SEQ_CST)) {
            if (!fixed)
                token = x86::current_cpu().id.value % Stripes;
            __atomic_add_fetch(&readers_[token].count, 1u, __ATOMIC_SEQ_CST);
            // Either the writer observes our counter, or we observe its closed
            // admission gate before accessing protected data. SC order closes
            // the store/load race across these two different cache lines.
            if (!__atomic_load_n(&blocked_, __ATOMIC_SEQ_CST))
                return true;
            __atomic_sub_fetch(&readers_[token].count, 1u, __ATOMIC_SEQ_CST);
            retry = true;
        }
    }
    if (retry)
        writers_queue_.wake_one(); // A writer may have seen the transient reader.

    struct Reader {
        StripedRwLock* lock;
        unsigned* token;
        bool fixed;
    } context{this, &token, fixed};

    const auto result = readers_queue_.wait(
        [](void* p) {
            auto& reader = *static_cast<Reader*>(p);
            auto& lock = *reader.lock;
            LockedIrq guard(lock.state_lock_);
            if (__atomic_load_n(&lock.blocked_, __ATOMIC_RELAXED))
                return false;
            if (!reader.fixed)
                *reader.token = x86::current_cpu().id.value % Stripes;
            __atomic_add_fetch(&lock.readers_[*reader.token].count, 1u, __ATOMIC_SEQ_CST);
            return true;
        },
        &context);
    // Pass admission to one sleeping reader after acquiring our lease. Waking
    // the entire population at every writer release causes quadratic retries
    // when a VM teardown stream repeatedly closes the gate. A new writer can
    // stop this chain; its eventual release starts it again.
    if (result == WaitResult::ready)
        readers_queue_.wake_one();
    return result == WaitResult::ready;
}

template <unsigned Stripes> bool StripedRwLock<Stripes>::try_lock_shared(unsigned& token) {
    if (!preempt::can_block())
        return false;
    LockedIrq guard(state_lock_);
    if (__atomic_load_n(&blocked_, __ATOMIC_RELAXED))
        return false;
    token = x86::current_cpu().id.value % Stripes;
    __atomic_add_fetch(&readers_[token].count, 1u, __ATOMIC_SEQ_CST);
    return true;
}

template <unsigned Stripes> bool StripedRwLock<Stripes>::try_lock() {
    if (!preempt::can_block())
        return false;
    bool acquired = false;
    {
        LockedIrq guard(state_lock_);
        if (owner_ || writers_ || __atomic_load_n(&blocked_, __ATOMIC_RELAXED))
            return false;
        __atomic_store_n(&blocked_, true, __ATOMIC_SEQ_CST);
        acquired = true;
        for (const auto& readers : readers_)
            if (__atomic_load_n(&readers.count, __ATOMIC_SEQ_CST)) {
                acquired = false;
                break;
            }
        if (acquired)
            owner_ = current();
        else
            __atomic_store_n(&blocked_, false, __ATOMIC_SEQ_CST);
    }
    // A reader may have parked after observing the transient closed gate.
    if (!acquired)
        readers_queue_.wake_one();
    return acquired;
}

template <unsigned Stripes> bool StripedRwLock<Stripes>::lock() {
    if (!preempt::can_block())
        return false;
    {
        LockedIrq guard(state_lock_);
        if (owner_ == current())
            debug::panic("rwlock", "recursive writer");
        ++writers_;
        __atomic_store_n(&blocked_, true, __ATOMIC_SEQ_CST);
    }
    const auto result = writers_queue_.wait(
        [](void* p) {
            auto& lock = *static_cast<StripedRwLock*>(p);
            LockedIrq guard(lock.state_lock_);
            if (lock.owner_)
                return false;
            for (const auto& readers : lock.readers_)
                if (__atomic_load_n(&readers.count, __ATOMIC_SEQ_CST))
                    return false;
            --lock.writers_;
            lock.owner_ = current();
            return true;
        },
        this);
    // Untimed, uninterruptible waits cannot fail after the context check.
    if (result != WaitResult::ready)
        debug::panic("rwlock", "invalid writer wait");
    return true;
}

template <unsigned Stripes> void StripedRwLock<Stripes>::unlock_shared(unsigned token) {
    if (token >= Stripes || !__atomic_fetch_sub(&readers_[token].count, 1u, __ATOMIC_SEQ_CST))
        debug::panic("rwlock", "unbalanced reader unlock");
    // Releasing on another CPU still decrements the acquisition counter. Wake
    // through the queue after publication, without holding the writer-state lock.
    if (__atomic_load_n(&blocked_, __ATOMIC_SEQ_CST))
        writers_queue_.wake_one();
}

template <unsigned Stripes> void StripedRwLock<Stripes>::unlock() {
    bool writers;
    {
        LockedIrq guard(state_lock_);
        if (!owner_ || owner_ != current())
            debug::panic("rwlock", "unlock by non-owner");
        owner_ = nullptr;
        writers = writers_ != 0;
        if (!writers)
            __atomic_store_n(&blocked_, false, __ATOMIC_SEQ_CST);
    }
    if (writers)
        writers_queue_.wake_one();
    else
        readers_queue_.wake_one();
}

template class StripedRwLock<x86::max_cpus>;
template class StripedRwLock<4>;

// Keep an owning reference across the wait. exited wakes joiners before
// retirement is published, so wait for the idle continuation to finish too.
WaitResult join(Thread& t, uint64_t deadline) {
    if (&t == current() || !preempt::can_block())
        return WaitResult::invalid;
    retain(t);
    const auto result = t.joiners.wait(
        [](void* p) { return __atomic_load_n(&static_cast<Thread*>(p)->exited, __ATOMIC_ACQUIRE); },
        &t, deadline);
    if (result == WaitResult::ready)
        while (!finished(t))
            yield();
    release(t);
    return result;
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/irq_state.hpp>
#include <kernel/preempt.hpp>
#if TUNIX_SCHED_DEBUG
#include <kernel/cpu.hpp>
#include <kernel/debug.hpp>
#endif

namespace kernel {
/**
 * CPU-pinning lock for short nonblocking critical sections; leaves IF unchanged.
 * Use LockedIrq if a hard IRQ can touch the lock. Pair each acquisition with
 * unlock on the owning CPU. Neither form may be acquired from NMI/IST or held
 * across a context switch, synchronous smp::call(), or blocking operation.
 * @see [Locking contracts](synchronization.md)
 */
class SpinLock {
public:
    constexpr SpinLock() = default;
    SpinLock(const SpinLock&) = delete;
    SpinLock& operator=(const SpinLock&) = delete;

    // Optional diagnostic flag starts false; set it if acquisition has to wait.
    void lock(bool* contended = nullptr) {
        preempt::disable();
#if TUNIX_SCHED_DEBUG
        if (__atomic_load_n(&owner_, __ATOMIC_RELAXED) == x86::current_cpu().id.value)
            debug::panic("lock", "recursive spinlock or missing IRQ exclusion");
#endif

        // Test-and-test-and-set avoids repeatedly requesting exclusive cache
        // ownership while another CPU holds the lock.
        while (__atomic_exchange_n(&held_, true, __ATOMIC_ACQUIRE)) {
            if (contended)
                *contended = true;
            while (__atomic_load_n(&held_, __ATOMIC_RELAXED))
                asm volatile("pause");
        }
#if TUNIX_SCHED_DEBUG
        __atomic_store_n(&owner_, x86::current_cpu().id.value, __ATOMIC_RELAXED);
#endif
    }

    void unlock() {
#if TUNIX_SCHED_DEBUG
        if (__atomic_load_n(&owner_, __ATOMIC_RELAXED) != x86::current_cpu().id.value)
            debug::panic("lock", "spinlock unlock on wrong CPU");
        __atomic_store_n(&owner_, UINT32_MAX, __ATOMIC_RELAXED);
#endif
        __atomic_store_n(&held_, false, __ATOMIC_RELEASE);
        preempt::enable();
    }

private:
    bool held_ = false;
#if TUNIX_SCHED_DEBUG
    uint32_t owner_ = UINT32_MAX;
#endif
};

/**
 * Save IF before acquiring the lock; unlock while IF remains masked, then
 * restore the caller's state and service any pending safe reschedule.
 *
 * Scope guard combining interrupt exclusion with SpinLock ownership.
 * Declare it inside the smallest critical scope; destruction unlocks before
 * restoring the previous interrupt state. Do not perform RPC or blocking I/O.
 * @code
 * {
 *     kernel::LockedIrq guard(lock);
 *     // Inspect or publish protected metadata.
 * }
 * // Release displaced references or call a backend here.
 * @endcode
 * @see [Subsystem contract](synchronization.md)
 */
class LockedIrq {
public:
    explicit LockedIrq(SpinLock& lock) : lock_(lock), state_(x86::irq_save()) {
        lock_.lock();
    }

    ~LockedIrq() {
        lock_.unlock();
        x86::irq_restore(state_);
    }

    LockedIrq(const LockedIrq&) = delete;
    LockedIrq& operator=(const LockedIrq&) = delete;

private:
    SpinLock& lock_;
    x86::IrqState state_;
};
}

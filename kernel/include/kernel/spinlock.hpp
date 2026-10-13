#pragma once
#include <kernel/irq_state.hpp>
namespace kernel {
class SpinLock {
public:
    void lock() {
        while (__atomic_exchange_n(&held_, true, __ATOMIC_ACQUIRE))
            while (__atomic_load_n(&held_, __ATOMIC_RELAXED)) asm volatile("pause");
    }
    void unlock() { __atomic_store_n(&held_, false, __ATOMIC_RELEASE); }
private:
    bool held_ = false;
};
class LockedIrq {
public:
    explicit LockedIrq(SpinLock& lock) : lock_(lock), state_(x86::irq_save()) { lock_.lock(); }
    ~LockedIrq() { lock_.unlock(); x86::irq_restore(state_); }
    LockedIrq(const LockedIrq&) = delete;
    LockedIrq& operator=(const LockedIrq&) = delete;
private:
    SpinLock& lock_;
    x86::IrqState state_;
};
}

#pragma once
#include <kernel/spinlock.hpp>
#include <kernel/smp.hpp>
#include <kernel/x86_io.hpp>
namespace kernel::memory {
inline unsigned memory_pins[x86::max_cpus]{};
inline bool allocation_context() {
    x86::IrqGuard guard;
    const auto& cpu = x86::current_cpu();
    return !cpu.interrupt_depth && !cpu.draining_work && preempt::depth() == memory_pins[cpu.id.value];
}
// Lock order: heap -> VM -> physical allocator. TLB handlers take none of
// these locks. Contenders must service IPIs even when their caller masked IF.
class MutationGuard {
public:
    explicit MutationGuard(SpinLock& lock) : lock_(lock), flags_(x86::irq_save()) {
        preempt::disable();
        ++memory_pins[x86::current_cpu().id.value];
        if (smp::online_count() > 1) x86::enable_interrupts();
        lock_.lock();
        ++memory_pins[x86::current_cpu().id.value];
        x86::disable_interrupts();
    }
    ~MutationGuard() {
        auto& pins = memory_pins[x86::current_cpu().id.value];
        --pins; lock_.unlock(); --pins; preempt::enable(); x86::irq_restore(flags_);
    }
    MutationGuard(const MutationGuard&) = delete;
    MutationGuard& operator=(const MutationGuard&) = delete;
private:
    SpinLock& lock_;
    x86::IrqState flags_;
};
}

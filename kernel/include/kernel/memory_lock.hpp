#pragma once
#include <kernel/spinlock.hpp>
#include <kernel/smp.hpp>
#include <kernel/x86_io.hpp>

namespace kernel::memory {
struct alignas(64) MemoryNesting {
    unsigned pins = 0;
    uint64_t checkpoints = 0;
};

inline MemoryNesting memory_nesting[x86::max_cpus]{};

// Caller masks interrupts or pins its CPU before retaining this reference.
inline unsigned& local_memory_pins() {
    return memory_nesting[x86::current_cpu().id.value].pins;
}

bool vm_transaction_active();
// Only between owned chunks, with no locks, table pointers, or CPU-local
// transaction retained. Temporarily releases all internal memory pins.
void memory_checkpoint();
uint64_t memory_checkpoints();

// Internal memory pins are permitted, but external preemption exclusions
// are not: blocking on a peer while holding its needed lock can deadlock.
inline bool allocation_context() {
    x86::IrqGuard guard;
    const auto& cpu = x86::current_cpu();
    return !cpu.interrupt_depth && !cpu.draining_work && preempt::depth() == local_memory_pins();
}

// Internal memory operations may pin their CPU without holding a shared lock.
class MemoryPin {
public:
    MemoryPin() {
        const auto flags = x86::irq_save();
        preempt::disable();
        ++local_memory_pins();
        x86::irq_restore(flags);
    }

    ~MemoryPin() {
        const auto flags = x86::irq_save();
        --local_memory_pins();
        preempt::enable();
        x86::irq_restore(flags);
    }

    MemoryPin(const MemoryPin&) = delete;
    MemoryPin& operator=(const MemoryPin&) = delete;
};

// Heap/cache locks never nest VM operations. Domain/shard locks use ascending order.
}

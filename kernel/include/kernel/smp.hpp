#pragma once
#include <kernel/cpu.hpp>

namespace kernel::smp {
using Function = void (*)(void*);
bool initialize();
uint32_t online_count();
// Synchronous process-context RPC, serialized per destination. Callback runs
// with IF clear, must be bounded and cannot block/allocate/call another CPU.
// Caller must hold no spinlock or preemption exclusion. Prior IF restored;
// the implementation pins the caller while temporarily enabling interrupts.
bool call(x86::CpuId target, Function function, void* context);
// No page-table locks held. Pins its sender and services incoming IPIs while
// waiting; supports simultaneous senders. The default invalidates the full CR3.
void shootdown(const uintptr_t* addresses = nullptr, size_t length = 0, bool full = true,
               uint32_t cpu_mask = UINT32_MAX);
uint64_t shootdown_count();
bool self_test();
}

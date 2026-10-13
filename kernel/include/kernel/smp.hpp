#pragma once
#include <kernel/cpu.hpp>
namespace kernel::smp {
using Function = void (*)(void*);
bool initialize();
uint32_t online_count();
// Synchronous process-context RPC, serialized per destination. Callback runs
// with IF clear, must be bounded and cannot block/allocate/call another CPU.
// Caller must hold no lock needed by any interrupt handler. Prior IF restored.
bool call(x86::CpuId target, Function function, void* context);
void shootdown(); // BSP page-table writer, IF clear; flush all online CPUs.
bool self_test();
}

#pragma once
#include <kernel/cpu.hpp>
namespace kernel::thread {
struct Thread;
using Function = void (*)(void*);
// Minimal cooperative, CPU-affine kernel threads. Creation/reaping is BSP-only;
// stacks are guarded, allocations happen outside interrupt context. Online AP
// publication uses the call mailbox; threads do not migrate between CPUs.
Thread* create(Function function, void* context, x86::CpuId cpu = {0});
void yield();
bool sleep_until(uint64_t deadline);
bool finished(const Thread& thread);
bool reap(Thread& thread);
void initialize_local();
bool run_one();
[[noreturn]] void idle();
bool self_test();
}

#pragma once
#include <kernel/cpu.hpp>
#include <kernel/process.hpp>
#include <tunix/abi.h>

namespace kernel::thread {
struct Thread;

struct Id {
    uint64_t value;
};

using Function = void (*)(void*);
using CpuMask = uint64_t;
constexpr x86::CpuId automatic_cpu{UINT32_MAX};
// Explicit CPU selects singleton affinity; the default allows all online CPUs.
Thread* create(Function function, void* context, x86::CpuId cpu = automatic_cpu);
Thread* create(process::Process& owner, Function function, void* context,
               x86::CpuId cpu = automatic_cpu, task_resource::Error* error = nullptr);
Thread* create_suspended(process::Process& owner, Function function, void* context,
                         task_resource::Error* error = nullptr);
bool start(Thread& thread); // Publish fully prepared execution state once.
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
bool initial_weight(Thread& thread, uint32_t weight); // Unpublished diagnostic tasks only.
#endif
bool cancel(Thread& thread); // Consume an unpublished creator reference.
void notify(Thread& thread); // IRQ-safe reschedule kick; caller owns its lifetime.
[[noreturn]] void exit_current();
// Asynchronous: pending waits finish timer cleanup on their previous CPU.
// Workers reject affinity changes. Callers must own a live reference.
bool set_affinity(Thread& thread, CpuMask mask);
// Caller owns the thread lifetime. Sleepable context, no locks held. The slow
// path pins placement only while the target is running, then samples via RPC.
bool usage_times(Thread&, account::Usage&, bool force_rpc = false);
/// Current-thread diagnostic sample only: no RPC, allocation, or scheduler lock.
/// Caller must be in thread context; context points to that thread's scope stack.
bool profile_sample(uint64_t& wall, uint64_t& cpu, void**& context);
CpuMask affinity(const Thread& thread);
x86::CpuId assigned_cpu(Thread& thread);
void reschedule();           // Scheduler checkpoint, including preemptible deferred workers.
void reschedule_if_needed(); // Reevaluate fair policy for an involuntary checkpoint.
bool start_workers();
void wake_worker(); // Current CPU, IRQ-safe.
bool is_worker();
bool worker_started();
bool in_deferred();
void set_deferred(bool active);
bool multitasking_self_test();
#if TUNIX_SELF_TESTS
void diagnose_scheduler();
#endif
Thread* current();           // Borrowed, current thread only. Null on the boot/idle stack.
bool interruption_pending(); // Current-thread signal/termination flag; false without a thread.
Id id(const Thread& thread);
process::Process& owner(const Thread& thread);
// create returns one owning reference; retain/release manage extra references.
// reap consumes the sole owning reference after execution and callbacks stop.
// Callers must own a live reference before retaining; raw stale pointers fail
// that contract even if a later thread occupies the same slot.
void retain(Thread& thread);
void release(Thread& thread);
void yield();
bool sleep_until(uint64_t deadline);

// finished means the old stack is retired, not that storage was freed.
// reap additionally requires sole ownership and quiescent timer/deferred state.
bool finished(const Thread& thread);
// Success immediately invalidates the pointer, including object metadata.
bool reap(Thread& thread);
void prepare_cpu_shadows(x86::CpuLocal& cpu); // BSP, before AP startup.
void initialize_local();
void initialize_domains(); // BSP after immutable topology publication, before persistent workers.

// The boot/idle continuation calls run_one; a running thread uses yield or
// wait instead. idle never returns and runs the CPU's scheduling/work loop.
bool run_one();
[[noreturn]] void idle();
bool self_test();
uint64_t slice_deadline(); // Timer-core hooks; owner CPU, IF clear.
void on_timer(uint64_t now);
uint64_t preemptions();
bool execution_statistics(tunix_thread_stats&); // Current thread only; diagnostic builds.
uint64_t clamp_time(uint64_t candidate);        // Owner CPU, IF clear; no shared atomic.
bool extended_state_self_test(bool migrate = false);
}

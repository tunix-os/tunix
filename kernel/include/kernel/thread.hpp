// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/cpu.hpp>
#include <kernel/process.hpp>
#include <kernel/object_index.hpp>
#include <tunix/abi.h>
#if TUNIX_SCHED_WAKE_PROFILE
#include <tunix/ipc_stats.h>
#endif

namespace kernel::x86 {
class CpuBitmap;
}

namespace kernel::thread {

/// Worst-case thread charge used to size the boot admission budget.
size_t admission_cost();
struct Thread;

struct Id {
    uint64_t value;
};

using Function = void (*)(void*);
constexpr x86::CpuId automatic_cpu{UINT32_MAX};
// Explicit CPU selects singleton affinity; the default allows all online CPUs.
Thread* create(Function function, void* context, x86::CpuId cpu = automatic_cpu);
Thread* create(process::Process& owner, Function function, void* context,
               x86::CpuId cpu = automatic_cpu, task_resource::Error* error = nullptr);
Thread* create_suspended(process::Process& owner, Function function, void* context,
                         task_resource::Error* error = nullptr);
bool start(Thread& thread); // Publish fully prepared execution state once.
enum class Policy : uint8_t { other, fifo, round_robin };
enum class SchedulingChange { policy_and_priority, process_priority, thread_priority };

struct Scheduling {
    Policy policy = Policy::other;
    unsigned priority = 0;
};

inline constexpr uint64_t realtime_quantum_ns = 5000000;
/// Authorize the change before calling. A running target applies it at its next handoff.
long set_scheduling(Thread&, Scheduling, SchedulingChange = SchedulingChange::policy_and_priority);
/// Update fair policy under the thread and owning run queue locks.
void set_fair_weight(Thread&, uint32_t weight);
long set_latency_hint(Thread&, unsigned hint);
long get_latency_hint(Thread&);
long get_scheduling(Thread&, Scheduling&);

/**
 * Intrusive priority source owned by a synchronization object. The protocol
 * retains the target through withdrawal and serializes changes to the source.
 * Passing zero withdraws it. Operating on a different target first requires
 * withdrawing it from the old owner.
 */
class PrioritySource {
public:
    PrioritySource() = default;
    PrioritySource(const PrioritySource&) = delete;
    PrioritySource& operator=(const PrioritySource&) = delete;

private:
    friend long update_priority(Thread&, PrioritySource&, unsigned);
    ObjectNode node_;
    Thread* target_ = nullptr;
};

long update_priority(Thread&, PrioritySource&, unsigned);
unsigned effective_priority(Thread&);
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
bool initial_weight(Thread& thread, uint32_t weight); // Unpublished diagnostic tasks only.
#endif
bool cancel(Thread& thread); // Consume an unpublished creator reference.
void notify(Thread& thread); // IRQ-safe reschedule kick; caller owns its lifetime.
[[noreturn]] void exit_current();
// Asynchronous: pending waits finish timer cleanup on their previous CPU.
// CPU-local deferred workers reject affinity changes. Other driver/background
// threads use the ordinary affinity rules. Callers must own a live reference.
bool set_affinity(Thread& thread, CpuMask mask);
bool set_affinity(Thread& thread, const x86::CpuBitmap& mask);
void requested_affinity(Thread& thread, x86::CpuBitmap& snapshot);
/// Initialize a private suspended task before publication. Snapshot the creator's requested
/// placement under its lock, including during a temporary BSP override.
bool inherit_affinity(Thread& child, Thread* creator, const x86::CpuBitmap& ceiling);
// Caller owns the thread lifetime. Sleepable context, no locks held. The slow
// path pins placement only while the target is running, then samples via RPC.
bool usage_times(Thread&, account::Usage&, bool force_rpc = false);
user::CpuTimerWatch& cpu_timer_watch(Thread&);
bool cpu_timer_sample(const Thread&, uint64_t now, uint64_t& used);
/// Current-thread diagnostic sample only: no RPC, allocation, or scheduler lock.
/// Caller must be in thread context; context points to that thread's scope stack.
bool profile_sample(uint64_t& wall, uint64_t& cpu, void**& context);
CpuMask affinity(const Thread& thread); // Effective kernel execution mask.
/// Requested mask, including updates deferred until BSP control returns.
CpuMask requested_affinity(Thread& thread);

/** Temporary sleepable BSP execution for IRQ/control operations.
 * Nested scopes retain CPU 0 until the outermost scope ends. Concurrent affinity
 * SET updates the requested mask without moving a control operation off its CPU;
 * GET reports that request. Exit applies the latest request, never a stale saved
 * mask. Do not use for data workers or hold spinlocks across construction.
 * @see [Thread affinity and kernel control](thread-affinity.md)
 */
class BspControlScope {
public:
    BspControlScope();
    ~BspControlScope();
    BspControlScope(const BspControlScope&) = delete;
    BspControlScope& operator=(const BspControlScope&) = delete;

private:
    Thread* thread_; ///< Borrowed caller; this stack scope cannot outlive its thread.
};

x86::CpuId assigned_cpu(Thread& thread);
void reschedule();           // Scheduler checkpoint, including preemptible deferred workers.
void reschedule_if_needed(); // Reevaluate fair policy for an involuntary checkpoint.
#if TUNIX_WORKER_MIGRATION_TEST
/// Diagnostic entry probe for ordinary workers; never call for CPU-local consumers.
void verify_migratable_worker(const char* role);
#else
inline void verify_migratable_worker(const char*) {}
#endif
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
Thread* current();
/// Base of the current task stack containing this frame, or zero.
/// With interrupts masked, return the current task's stack base if it covers address.
uintptr_t stack_base_for(uintptr_t address);
bool interruption_pending(); // Current-thread signal/termination flag; false without a thread.
Id id(const Thread& thread);
process::Process& owner(const Thread& thread);
// create returns one owning reference; retain/release manage extra references.
// reap consumes the sole owning reference after execution and callbacks stop.
// Callers must own a live reference before retaining; raw stale pointers fail
// that contract even if a later thread occupies the same slot.
void retain(Thread& thread);
void release(Thread& thread);
/// Bridge a short IPC dependency while no other thread can run locally. The
/// caller holds no locks, pins the monitored kernel address, and must always
/// recheck its real predicate after registering a normal wait.
void handoff(const uint64_t& word, uint64_t expected);
void yield();
bool sleep_until(uint64_t deadline);

// finished means the old stack is retired, not that storage was freed.
// reap additionally requires sole ownership and quiescent timer/deferred state.
bool finished(const Thread& thread);
// Success immediately invalidates the pointer, including object metadata.
bool reap(Thread& thread);
bool prepare_secondary_schedulers(size_t count); // BSP, before constructing AP tasks.
void prepare_cpu_shadows(x86::CpuLocal& cpu);    // BSP, before AP startup.
void initialize_local();
void initialize_domains(); // BSP after immutable topology publication, before persistent workers.

// The boot/idle continuation calls run_one; a running thread uses yield or
// wait instead. idle never returns and runs the CPU's scheduling/work loop.
bool run_one();
[[noreturn]] void idle();
bool self_test();
#if TUNIX_SELF_TESTS && TUNIX_SCHED_EEVDF
bool realtime_affinity_self_test();
#endif
uint64_t slice_deadline(); // Timer-core hooks; owner CPU, IF clear.
void on_timer(uint64_t now);
uint64_t preemptions();
#if TUNIX_SCHED_WAKE_PROFILE
void profile_syscall(Thread&, uint64_t number, uint64_t operation, long result);
tunix_ipc_stats ipc_statistics(const Thread&); // Requires a retained task.
#endif
bool execution_statistics(tunix_thread_stats&); // Current thread only; diagnostic builds.
uint64_t clamp_time(uint64_t candidate);        // Owner CPU, IF clear; no shared atomic.
bool extended_state_self_test(bool migrate = false);
}

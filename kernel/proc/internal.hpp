// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/thread.hpp>
#include <kernel/workload_resources.hpp>
#include <kernel/cpu_bitmap.hpp>
#include <kernel/wait.hpp>
#include <kernel/process.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/debug.hpp>
#include <kernel/xstate.hpp>
#include <kernel/scheduler_stats.hpp>
#include <kernel/fair_policy.hpp>
#include <kernel/realtime_policy.hpp>
#include <kernel/scheduler_peers.hpp>
#include <kernel/scheduler_placement.hpp>
#include <kernel/shared_policy.hpp>

namespace kernel::thread {

// Execution progresses ready -> running -> yielding/sleeping/dead. Only the
// off-stack idle continuation publishes yielding work or final retirement.
enum class State : uint8_t {
    free,
    constructing,
    ready,
    running,
    yielding,
    sleeping,
    dead,
    retired
};

struct Thread {
    Thread()
        :
#if TUNIX_SCHED_EEVDF
          fair(this),
#endif
          sleeper(wake, this, timer::Timer::Delivery::wait_timeout) {
    }

#if TUNIX_SCHED_EEVDF
    struct FairTask : sched::FairTask {
        Thread* thread;

        explicit FairTask(Thread* value) : thread(value) {}
    } fair;

    struct RealtimeTask : sched::RealtimeEntity {
        Thread* thread;

        explicit RealtimeTask(Thread* value) : thread(value) {}
    } realtime{this};

#if TUNIX_SCHED_EEVDF
    sched::HandoffHistory handoff;
#endif

    bool realtime_yield = false; ///< Published by the on-stack owner before an explicit yield.
    Scheduling scheduling;
    ObjectIndex priority_sources; ///< Thread lock, highest-priority contribution first.
    unsigned priority_floor = 0;  ///< Cached maximum for dispatch policy changes.
    bool schedule_pending = false;
    sched::RealtimeChange schedule_order =
        sched::RealtimeChange::policy_and_priority; ///< Thread lock.

    Thread* fair_previous = nullptr;
    unsigned fair_cpu = 0;
    int64_t fair_lag = 0;
    bool fair_lease = false;
    uint64_t smt_wake_after = 0; ///< Thread lock. Earliest repeat SMT wake migration.
#if TUNIX_SCHED_LLC_ASSIST
    bool fair_linked = false, fair_mobile = false; // Owning queue lock.
    uint64_t balance_after = 0;                    // Ready queue or detached Thread ownership.
    sched::PeerCursor balance_peers;               // Owning queue lock.
#endif
#endif

#if TUNIX_SCHED_SHARED
    struct SharedTask : sched::SharedTask {
        Thread* thread = nullptr;
    } shared;

    unsigned shared_domain = 0;
    bool shared_lease = false;
    Thread *mobile_prev = nullptr, *mobile_next = nullptr; // Under owning shared-domain lock.
    uint64_t shared_after = 0;
    sched::PeerCursor shared_peers;
#endif

    x86::xstate::Context machine;
    memory::PageAllocation extended_state;
    memory::PageAllocation allocation;
    memory::PageAllocation shadow;
    Function function = nullptr;
    void* context = nullptr;
    void* user_data = nullptr;        // Owned by the userspace lifecycle/reaper.
    bool interrupt_requested = false; // Interruptible waits only, release/acquire.
    Thread* next = nullptr;           // Run queue only.
    Thread* process_next = nullptr;
    Thread* process_previous = nullptr;
    task_resource::Ticket charge;
    process::Process* process = nullptr;
    Id identity{};
    void* storage_profile_context = nullptr; // Current-thread diagnostic scope stack.
    account::Timeline cpu_time; // Execution lifetime; retained through thread retirement.
    user::CpuTimerWatch cpu_timer_clock;
    user::workload::Controller* io_owner = nullptr; ///< Borrowed through a pinned I/O scope.
    user::workload::CpuSlice bandwidth; ///< Only active with an application CPU ceiling.
    uint64_t clock_floor = 0;           // Running owner only, preserved across migration.
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    uint64_t execution_start = 0, scheduled_ns = 0, dispatches = 0;
    uint64_t execution_preemptions = 0, migrations = 0, parks = 0;
    unsigned last_execution_cpu = UINT32_MAX;
#endif
#if TUNIX_PERF_TESTS
    RunStatistics run_stats;
    uint64_t ready_since = 0, burst_ns = 0;
    bool ready_timed = false;
    bool wake_timed = false;
    uint64_t wake_since = 0;
#endif
    unsigned references = 2; // Creator and execution lifetime.
    SpinLock lock;
    x86::CpuId cpu{};
    x86::CpuBitmap affinity{1};      // Effective scheduler mask.
    x86::CpuBitmap affinity_restore; // Requested mask while a BSP control scope is active.
    unsigned bsp_scopes = 0;         // Owner-thread nesting; all fields protected by lock.
    unsigned migration_pins = 0;

    // A remote wake records wake_pending while on_cpu is true. Publishing
    // the same active stack to another run queue would permit double execution.
    bool on_cpu = false, wake_pending = false, deferred_active = false;
    bool worker = false, exited = false;

    // Run, process, and wait queues use different intrusive links. A thread
    // may belong to a process while independently queued for a wait or run.
    Thread* wait_next = nullptr;
    Thread* wait_previous = nullptr;
    WaitQueue* wait_queue = nullptr;
#if TUNIX_SCHED_WAKE_PROFILE
    tunix_ipc_stats ipc_profile{};

    // Only the executing thread or its owning scheduler can increment.
    // Observers may sample from another CPU. Avoid locked RMWs in a trace.
    void record(tunix_ipc_counter index, uint64_t count = 1) {
        auto& word = ipc_profile.value[index];
        __atomic_store_n(&word, __atomic_load_n(&word, __ATOMIC_RELAXED) + count, __ATOMIC_RELAXED);
    }

    uint64_t profile_pending = 0, profile_wake = 0, profile_dispatch = 0;
#endif
#if TUNIX_KEY_LATENCY_PROFILE
    // Placement is captured under publication exclusion. Dispatch CPU is
    // captured separately because the selected worker can migrate before fetch.
    uint64_t profile_placed = 0, profile_unsafe_return = 0;
    unsigned profile_dispatch_cpu = 0, profile_destination = 0;
    bool profile_latency_enqueue = false;
#endif
    sched::WakeEnrollment wake_enrollment;
    sched::WakeTicket wake_ticket;
    bool timed_park = false, wait_pin_released = false;
    WaitResult wait_result = WaitResult::invalid;
    bool waiting = false;
    WaitQueue joiners, sleep_queue;
    State state = State::free;
#if TUNIX_SCHED_DEBUG
    bool on_run_queue = false;
#endif
    static void wake(void* pointer);
    timer::Timer sleeper;
};

// Internal wait/scheduler boundary. Caller holds t.lock for wake_locked;
// park_current requires IF clear, no held locks, and a prepared sleeping state.
void wake_locked(Thread& t, WakePlacement);
void park_current();

// Policy contains queue ordering only. State/lifetime/context switch stay in
// the scheduler. Caller holds the owning run queue lock with IRQs masked.
class FifoPolicy {
public:
    void enqueue(Thread& thread) {
#if TUNIX_SCHED_DEBUG
        if (thread.on_run_queue)
            debug::panic("scheduler", "duplicate enqueue");
        thread.on_run_queue = true;
#endif
        thread.next = nullptr;
        if (tail_)
            tail_->next = &thread;
        else
            head_ = &thread;
        tail_ = &thread;
    }

    Thread* pick_next() {
        auto* t = head_;
        if (t) {
            head_ = t->next;
            if (!head_)
                tail_ = nullptr;
            t->next = nullptr;
        }
#if TUNIX_SCHED_DEBUG
        if (t) {
            if (!t->on_run_queue)
                debug::panic("scheduler", "missing queue membership");
            t->on_run_queue = false;
        }
#endif
        return t;
    }

    // Scan for an eligible unpinned thread rather than moving a blocked
    // timer owner. Queue ordering remains deliberately simple FIFO.
    Thread* steal(unsigned cpu) {
        Thread* previous = nullptr;
        for (auto* t = head_; t; previous = t, t = t->next) {
            if (!t->affinity.contains(cpu) || __atomic_load_n(&t->migration_pins, __ATOMIC_RELAXED))
                continue;
            if (previous)
                previous->next = t->next;
            else
                head_ = t->next;
            if (tail_ == t)
                tail_ = previous;
            t->next = nullptr;
#if TUNIX_SCHED_DEBUG
            t->on_run_queue = false;
#endif
            return t;
        }
        return nullptr;
    }

    bool empty() const {
        return !head_;
    }

private:
    Thread* head_ = nullptr;
    Thread* tail_ = nullptr;
};
}

namespace kernel::process {
void attach(Process& process, thread::Thread& thread);
void detach(Process& process, thread::Thread& thread);
}

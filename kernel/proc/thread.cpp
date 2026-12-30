// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#if TUNIX_SCHED_WAKE_PROFILE
#include <tunix/service.h>
#endif
#include "workload.hpp"
#if TUNIX_SCHED_WORKLOAD_GROUPS
#include <kernel/fair_hierarchy.hpp>
#endif
#include <kernel/interactive_profile.hpp>
#include <kernel/boot_cpu_array.hpp>
#include <kernel/tuning.hpp>
#include <kernel/preempt.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/heap.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/queued_spinlock.hpp>
#include <kernel/clock.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/debug.hpp>
#include <kernel/smp.hpp>
#include <kernel/apic.hpp>
#include <kernel/cpu_policy.hpp>
#include <kernel/scheduler_peers.hpp>
#include <kernel/userspace.hpp>
#include <kernel/task_index.hpp>
#include <new> // Placement construction only; no global allocating new/delete.

namespace kernel::thread {

bool interruption_pending() {
    auto* thread = current();
    return thread && __atomic_load_n(&thread->interrupt_requested, __ATOMIC_ACQUIRE);
}

namespace {
#if TUNIX_SCHED_WORKLOAD_GROUPS
// A thread funds at most one lane per level, regardless of CPU count. A
// lane can exist only while at least one attached descendant funds it.
// Move credits under IRQ exclusion, but allocate/free only in thread context.
SpinLock lane_pool_lock;
sched::FairLane* spare_lanes = nullptr;

sched::FairLane* take_lane() {
    LockedIrq guard(lane_pool_lock);
    auto* lane = spare_lanes;
    if (lane)
        spare_lanes = lane->spare;
    return lane;
}

void return_lane(sched::FairLane* lane) {
    LockedIrq guard(lane_pool_lock);
    lane->spare = spare_lanes;
    spare_lanes = lane;
}

constexpr sched::FairHierarchy::Pool lane_pool{take_lane, return_lane};

void drop_lane_credits(unsigned count) {
    sched::FairLane* removed = nullptr;
    {
        LockedIrq guard(lane_pool_lock);
        while (count--) {
            auto* lane = spare_lanes;
            if (!lane)
                debug::panic("scheduler", "missing workload lane credit");
            spare_lanes = lane->spare;
            lane->spare = removed;
            removed = lane;
        }
    }
    while (removed) {
        auto* lane = removed;
        removed = lane->spare;
        lane->~FairLane();
        if (!memory::deallocate(lane))
            debug::panic("scheduler", "workload lane reclamation failed");
    }
}

bool fund_lanes() {
    // Prepare privately. A failed thread admission publishes no credits.
    sched::FairLane* first = nullptr;
    sched::FairLane* last = nullptr;
    for (unsigned level = 0; level < sched::WorkloadPath::levels; ++level) {
        auto* storage = memory::allocate(sizeof(sched::FairLane), alignof(sched::FairLane));
        if (!storage) {
            while (first) {
                auto* lane = first;
                first = lane->spare;
                lane->~FairLane();
                if (!memory::deallocate(lane))
                    debug::panic("scheduler", "workload lane rollback failed");
            }
            return false;
        }
        auto* lane = new (storage) sched::FairLane;
        lane->spare = first;
        if (!first)
            last = lane;
        first = lane;
    }
    LockedIrq guard(lane_pool_lock);
    last->spare = spare_lanes;
    spare_lanes = first;
    return true;
}
#endif

#if TUNIX_SCHED_EEVDF
uint64_t fair_request(bool short_burst, tunix_latency_hint hint) {
    const auto request = tuning::get(tuning::scheduler_request);
    constexpr uint64_t cap = sched::FairPolicy::short_burst_ns;
    const bool shorten =
        short_burst && (hint == TU_LATENCY_INTERACTIVE ||
                        (hint == TU_LATENCY_AUTO && tuning::get(tuning::scheduler_adaptive)));
    return shorten && request > cap ? cap : request;
}
#endif

// Each CPU owns its current thread and idle continuation. Queue/load fields
// are shared with remote enqueue/steal operations under the queue protocol.
struct Scheduler {
    x86::xstate::Context idle;
    uintptr_t idle_top = 0;
    memory::PageAllocation idle_shadow;
    Thread* current = nullptr;
    SpinLock lock;
    FifoPolicy policy;
#if TUNIX_SCHED_EEVDF
    sched::RealtimeQueue realtime;
    sched::RealtimeBudget realtime_budget;
    uint64_t realtime_start = 0; // Local execution cursor, under the queue lock.
#if TUNIX_SCHED_WORKLOAD_GROUPS
    sched::FairHierarchy fair{fair_request, lane_pool};
#else
    sched::FairPolicy fair{fair_request};
#endif
    Thread *ready_head = nullptr, *ready_tail = nullptr;
    uint64_t fair_clock = 0;
#if TUNIX_SCHED_LLC_ASSIST
    Thread* assist_cursor = nullptr; // Queue-owned, updated by every unlink.
#if TUNIX_SCHED_TOPOLOGY
    uint64_t running_owner = 0; // Nonrecycled identity; zero for idle/common kernel owner.
#endif
    x86::CpuBitmap running_mask;

    // Remote idle CPUs read one destination bit as a hint. Source ownership
    // revalidates the task before a requested move can take effect.
    void publish_running_mask(const x86::CpuBitmap* allowed) {
        for (size_t word = 0; word < running_mask.words(); ++word)
            running_mask.store(word, allowed ? (*allowed)[word] : 0);
    }

    unsigned requested_cpu = UINT32_MAX;
    unsigned donor_cursor = 0; // Keep the ordinary pull cursor independent.
    bool probed_idle = false;
    uint64_t last_probe = 0;
    unsigned mobile_ready = 0; // Published demand hint; never a Thread pointer.
    sched::PeerCursor peers;
    sched::PeerCursor stream_peers;    // Owner CPU, under IRQ exclusion.
    uint64_t balance_due = UINT64_MAX; // Owner CPU only.
#endif
#endif
#if TUNIX_SCHED_EEVDF || TUNIX_SCHED_SHARED
    bool force_reschedule = false;
#endif
#if TUNIX_SCHED_SHARED
    unsigned shared_work = 0;
    sched::PeerCursor shared_peers;
#endif
    unsigned load = 0;
    bool ipi_pending = false;
    Thread* worker = nullptr;
    WaitQueue work_wait;
    uint64_t deadline = UINT64_MAX, preemptions = 0;

    uint64_t due() const {
        return __atomic_load_n(&deadline, __ATOMIC_RELAXED);
    }

    void set_due(uint64_t when) {
        __atomic_store_n(&deadline, when, __ATOMIC_RELAXED);
    }
#if TUNIX_PERF_TESTS
    SchedulerStatistics statistics;
#endif
};

#if TUNIX_SCHED_EEVDF
bool fair_admit(Scheduler& queue, Thread& task, uint64_t now) {
#if TUNIX_SCHED_WORKLOAD_GROUPS
    return queue.fair.admit(task.fair, now, task.fair_lag, process::workload_path(*task.process));
#else
    return queue.fair.admit(task.fair, now, task.fair_lag);
#endif
}

bool fair_owns(const Scheduler& queue, const Thread& task) {
#if TUNIX_SCHED_WORKLOAD_GROUPS
    return queue.fair.owns(task.fair);
#else
    return task.fair.owner() == &queue.fair;
#endif
}
#endif

constinit Scheduler boot_scheduler{};
OwnedArray<Scheduler> secondary_schedulers;

Scheduler& scheduler_for(unsigned cpu) {
    return cpu ? secondary_schedulers[cpu - 1] : boot_scheduler;
}

unsigned irq_probe_ok;

void preemption_probe(x86::InterruptFrame&) {
    __atomic_fetch_and(&irq_probe_ok,
                       x86::current_cpu().interrupt_depth == 1 && !preempt::can_block() &&
                           !sleep_until(0) &&
                           !smp::call(
                               {0}, [](void*) {}, nullptr),
                       __ATOMIC_RELAXED);
    preempt::request(); // Outermost IRQ return must now perform the handoff.
}

Scheduler& scheduler() {
    return scheduler_for(x86::current_cpu().id.value);
}

#if TUNIX_SCHED_EEVDF
constexpr uint64_t smt_wake_interval = 5000000;

static_assert(TUNIX_SCHED_PROTECT_NS >= 0 &&
              TUNIX_SCHED_PROTECT_NS <= sched::FairAccount::maximum_request);

void fair_check(bool result) {
    if (!result)
        debug::panic("scheduler", "EEVDF accounting/ownership failure");
}

// Queue lock serializes remote observations. The floor absorbs qualified TSC
// skew without imposing a globally contended timestamp on independent CPUs.
uint64_t fair_time(Scheduler& s) {
    const auto now = clock::now();
    if (now > s.fair_clock)
        s.fair_clock = now;
    return s.fair_clock;
}

Thread* fair_thread(sched::FairTask* task) {
    return task ? static_cast<Thread::FairTask*>(task)->thread : nullptr;
}

// Local selection uses the AVL. This list permits affinity-filtered idle
// stealing and constant-time removal of the locally selected task.
#if TUNIX_SCHED_LLC_ASSIST
constexpr uint64_t balance_interval = 5000000;

void update_mobile(Scheduler& s, Thread& t) {
    const bool mobile = !__atomic_load_n(&t.migration_pins, __ATOMIC_RELAXED) &&
                        t.affinity.single_cpu() != t.fair_cpu;
    if (mobile != t.fair_mobile) {
        if (mobile)
            __atomic_add_fetch(&s.mobile_ready, 1u, __ATOMIC_RELAXED);
        else
            __atomic_sub_fetch(&s.mobile_ready, 1u, __ATOMIC_RELAXED);
        t.fair_mobile = mobile;
    }
}
#endif

void fair_link(Scheduler& s, Thread& t) {
#if TUNIX_SCHED_LLC_ASSIST
    fair_check(!t.fair_linked && !t.fair_mobile);
    t.fair_linked = true;
    update_mobile(s, t);
#endif
#if TUNIX_SCHED_DEBUG
    fair_check(!t.on_run_queue);
    t.on_run_queue = true;
#endif
    t.fair_previous = s.ready_tail;
    t.next = nullptr;
    if (s.ready_tail)
        s.ready_tail->next = &t;
    else
        s.ready_head = &t;
    s.ready_tail = &t;
}

void fair_unlink(Scheduler& s, Thread& t) {
#if TUNIX_SCHED_LLC_ASSIST
    fair_check(t.fair_linked);
    t.fair_linked = false;
    if (t.fair_mobile) {
        __atomic_sub_fetch(&s.mobile_ready, 1u, __ATOMIC_RELAXED);
        t.fair_mobile = false;
    }
    if (s.assist_cursor == &t)
        s.assist_cursor = t.next;
#endif
#if TUNIX_SCHED_DEBUG
    fair_check(t.on_run_queue);
    t.on_run_queue = false;
#endif
    if (t.fair_previous)
        t.fair_previous->next = t.next;
    else
        s.ready_head = t.next;
    if (t.next)
        t.next->fair_previous = t.fair_previous;
    else
        s.ready_tail = t.fair_previous;
    t.next = t.fair_previous = nullptr;
}
#endif

// Only runqueue acquisitions are timed. IRQ exclusion makes per-CPU diagnostic
// writes single-owner; queue timing belongs to the queue protected by its lock.
class QueueGuard {
public:
    explicit QueueGuard(Scheduler& s) : s_(s), flags_(x86::irq_save()) {
#if TUNIX_PERF_TESTS
        const auto before = clock::now();
        bool contended = false;
        s_.lock.lock(&contended);
        acquired_ = clock::now();
        ++s_.statistics.queue.acquisitions;
        s_.statistics.queue.contentions += contended;
        s_.statistics.queue.acquire_ns += acquired_ - before;
#else
        s_.lock.lock();
#endif
    }

    ~QueueGuard() {
#if TUNIX_PERF_TESTS
        const auto duration = clock::now() - acquired_;
        auto& stats = s_.statistics.queue;
        stats.hold_ns += duration;
        if (duration > stats.hold_max_ns)
            stats.hold_max_ns = duration;
        const unsigned bucket = duration ? 63 - __builtin_clzll(duration) : 0;
        ++stats.hold_histogram[bucket < 32 ? bucket : 31];
#endif
        s_.lock.unlock();
        x86::irq_restore(flags_);
    }

    QueueGuard(const QueueGuard&) = delete;
    QueueGuard& operator=(const QueueGuard&) = delete;

private:
    Scheduler& s_;
    x86::IrqState flags_;
#if TUNIX_PERF_TESTS
    uint64_t acquired_;
#endif
};

// Coalesce remote reschedule IPIs until the target handles one. Queue
// publication precedes the kick, so a waking CPU can observe runnable work.
void kick(x86::CpuId cpu) {
    if (cpu.value == x86::current_cpu().id.value) {
#if TUNIX_SCHED_WAKE_PROFILE
        interactive::kick(interactive::Kick::local);
#endif
#if TUNIX_PERF_TESTS
        ++scheduler().statistics.local_kicks;
#endif
        preempt::request();
        return;
    }
    if (!__atomic_load_n(&x86::cpu_at(cpu).online, __ATOMIC_ACQUIRE))
        return;
    if (!__atomic_exchange_n(&scheduler_for(cpu.value).ipi_pending, true, __ATOMIC_ACQ_REL)) {
#if TUNIX_PERF_TESTS
        ++scheduler().statistics.remote_ipis;
#endif
#if TUNIX_SCHED_WAKE_PROFILE
        interactive::sent_ipi();
#endif
        if (!apic::send(x86::cpu_at(cpu).apic_id, apic::call_vector))
            debug::panic("scheduler", "reschedule IPI failed");
    } else {
#if TUNIX_SCHED_WAKE_PROFILE
        interactive::kick(interactive::Kick::outstanding);
#endif
#if TUNIX_PERF_TESTS
        ++scheduler().statistics.coalesced_ipis;
#endif
    }
}

#if TUNIX_SCHED_EEVDF
template <class Matches> bool sibling_matches(unsigned cpu, Matches matches) {
    return sched::any_sibling(
        cpu, smp::online_count(),
        [](unsigned i, unsigned word) { return x86::topology::get(i, word).siblings; }, matches);
}

bool busy_sibling(unsigned cpu) {
    return sibling_matches(cpu, [](unsigned peer) {
        return __atomic_load_n(&scheduler_for(peer).load, __ATOMIC_RELAXED) != 0;
    });
}
#endif

#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST && TUNIX_SCHED_TOPOLOGY
bool pairing_enabled() {
    return tuning::get(tuning::scheduler_smt) && tuning::get(tuning::scheduler_smt_process);
}

bool matching_sibling(unsigned cpu, uint64_t owner) {
    return owner && sibling_matches(cpu, [owner](unsigned peer) {
               return __atomic_load_n(&scheduler_for(peer).running_owner, __ATOMIC_RELAXED) ==
                      owner;
           });
}
#endif

// Timer cleanup and other migration pins override placement until ownership
// is released. Affinity can include prepared APs before online publication.
x86::CpuId placement(Thread& t) {
    if (t.migration_pins)
        return t.cpu;
    const auto only = t.affinity.single_cpu();
    if (only != UINT32_MAX)
        return {only};
#if TUNIX_SCHED_TOPOLOGY
    // Multi-CPU masks only include published CPUs. A CPU-specific boot
    // worker can target a prepared AP before it is counted as online.
    const auto count = smp::online_count();

    // Loads are independent scheduling hints. Sample them on demand so a
    // wakeup needs no per-CPU snapshot on the kernel stack.
    struct QueueLoads {
        sched::PlacementCpu operator[](unsigned cpu) const {
            return {__atomic_load_n(&scheduler_for(cpu).load, __ATOMIC_RELAXED), 0};
        }
    } cpus;

    auto siblings = [](unsigned cpu, unsigned word) {
        return x86::topology::get(cpu, word).siblings;
    };

    struct CacheMask {
        unsigned cpu;

        uint64_t operator[](unsigned word) const {
            return x86::topology::get(cpu, word).llc;
        }
    };

    const auto hint = process::preferred_cache_cpu(*t.process);
    const CacheMask preferred{hint < count ? hint : t.cpu.value};
    auto best = sched::place(cpus, count, t.affinity, preferred, t.cpu.value, siblings);
#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST
    if (best < count && best != t.cpu.value) {
        const auto group = x86::topology::get(best);
        const auto owner = process::id(*t.process).value;
        if (owner && group.cache_known && group.core_known && pairing_enabled() &&
            (count > 64 || (group.siblings & ~(uint64_t(1) << (best % 64)))))
            best = sched::pair_on_tie(
                cpus, count, t.affinity, CacheMask{best}, t.cpu.value, best, siblings,
                [owner](unsigned cpu) { return matching_sibling(cpu, owner); });
    }
#endif
    return {best};
#else
    auto best = t.cpu;
    unsigned minimum = UINT32_MAX;
    for (size_t word = 0; word < t.affinity.words(); ++word) {
        for (auto eligible = t.affinity.load(word); eligible; eligible &= eligible - 1) {
            const unsigned i = word * 64 + __builtin_ctzll(eligible);
            const auto load = __atomic_load_n(&scheduler_for(i).load, __ATOMIC_RELAXED);
            if (load < minimum || (load == minimum && i == t.cpu.value)) {
                minimum = load;
                best = {i};
            }
        }
    }
    return best;
#endif
}

#if TUNIX_SCHED_SHARED
#include "shared_scheduler.inc"
#endif

#if TUNIX_SCHED_EEVDF
sched::RealtimePolicy realtime_policy(Policy policy) {
    return policy == Policy::fifo ? sched::RealtimePolicy::fifo
                                  : sched::RealtimePolicy::round_robin;
}

Scheduling effective_schedule(const Thread& task) {
    auto schedule = task.scheduling;
    if (schedule.priority < task.priority_floor) {
        schedule.priority = task.priority_floor;
        if (schedule.policy == Policy::other)
            schedule.policy = Policy::fifo;
    }
    return schedule;
}

bool same_schedule(Scheduling a, Scheduling b) {
    return a.policy == b.policy && a.priority == b.priority;
}

// The thread lock excludes publication. No run queue may still be using
// the entity to select a runnable stack when this function is entered.
void apply_schedule_offstack(Thread& task) {
    if (!task.schedule_pending)
        return;
    if (task.on_cpu)
        debug::panic("scheduler", "policy change on active stack");
    const auto requested = effective_schedule(task);
    if (requested.policy == Policy::other) {
        fair_check(task.realtime.deactivate());
    } else {
        if (task.fair.owner()) {
            auto& source = scheduler_for(task.fair_cpu);
            QueueGuard queue(source);
            fair_check(source.fair.extract(task.fair, fair_time(source), task.fair_lag));
        }
        if (task.fair_lease) {
            task.fair_lease = false;
            release(task);
        }
        task.realtime_yield |= task.schedule_order == sched::RealtimeChange::policy_and_priority ||
                               requested.priority > task.realtime.priority();
        fair_check(task.realtime.configure(realtime_policy(requested.policy), requested.priority));
    }
    task.schedule_pending = false;
}
#endif

// Thread lock -> run queue lock. A dequeue drops the queue lock before taking
// the thread lock. Only off-stack threads may enter a run queue.
void enqueue(Thread& t, x86::CpuId destination = automatic_cpu) {
    if (t.on_cpu)
        debug::panic("scheduler", "publishing active stack");
#if TUNIX_SCHED_EEVDF
    const auto wake_ticket = t.wake_ticket;
#endif
    t.wake_ticket = {};
#if TUNIX_KEY_LATENCY_PROFILE
    const bool trace_latency = t.profile_latency_enqueue;
    t.profile_latency_enqueue = false;
    const auto record_placement = [&](x86::CpuId cpu) {
        if (trace_latency) {
            t.profile_placed = clock::now();
            t.profile_destination = cpu.value;
        }
    };
#endif
#if TUNIX_PERF_TESTS
    // Preserve the original timestamp when affinity revalidation requeues a
    // detached candidate. Blocked time and on-stack handoff time are excluded.
    if (!t.ready_timed) {
        t.ready_since = clock::now();
        t.ready_timed = true;
    }
#endif
#if TUNIX_SCHED_SHARED
    (void)destination;
#if TUNIX_KEY_LATENCY_PROFILE
    (void)record_placement;
#endif
    shared_enqueue(t);
#else
#if TUNIX_SCHED_EEVDF
    if (t.realtime.priority()) {
        if (!t.migration_pins && !t.affinity.contains(t.cpu.value))
            t.cpu = placement(t);
        auto& target = scheduler_for(t.cpu.value);
        {
            QueueGuard guard(target);
            const auto where = t.state == State::yielding && !t.realtime_yield
                                   ? sched::RealtimeEnqueue::resume
                                   : sched::RealtimeEnqueue::tail;
            t.realtime_yield = false;
            fair_check(target.realtime.insert(t.realtime, where));
#if TUNIX_KEY_LATENCY_PROFILE
            record_placement(t.cpu);
#endif
            __atomic_store_n(&t.state, State::ready, __ATOMIC_RELEASE);
            __atomic_add_fetch(&target.load, 1u, __ATOMIC_RELAXED);
        }
        kick(t.cpu);
        return;
    }
    const auto target = destination.value < smp::online_count() && !t.migration_pins &&
                                t.affinity.contains(destination.value)
                            ? destination
                        : t.fair.owner() && (t.migration_pins || t.affinity.contains(t.fair_cpu))
                            ? x86::CpuId{t.fair_cpu}
                            : placement(t);
    if (t.fair.owner()) {
        auto& old = scheduler_for(t.fair_cpu);
        bool use_timer = false;
        {
            QueueGuard guard(old);
            const auto now = fair_time(old);
            const bool waking = t.fair.state() == sched::FairState::sleeping ||
                                t.fair.state() == sched::FairState::delayed;
            if (waking)
                fair_check(old.fair.wake(t.fair, now));
            if (target.value != t.fair_cpu)
                fair_check(old.fair.extract(t.fair, now, t.fair_lag));
            else {
#if TUNIX_SCHED_WORKLOAD_GROUPS
                fair_check(old.fair.relocate(t.fair, now, process::workload_path(*t.process)));
#endif
                // Wake, selectable index, ready list and state publication
                // must be atomic to the destination CPU's selector.
                t.cpu = target;
#if TUNIX_KEY_LATENCY_PROFILE
                record_placement(target);
#endif
                __atomic_store_n(&t.state, State::ready, __ATOMIC_RELEASE);
                fair_link(old, t);
                const bool expedited =
                    wake_ticket.enrollment.source && old.fair.expedite(t.fair, wake_ticket);
#if TUNIX_KEY_LATENCY_PROFILE
                if (trace_latency)
                    old.fair.trace_wake(t.fair);
#endif
                __atomic_add_fetch(&old.load, 1u, __ATOMIC_RELAXED);
                // The busy owner will check this same runqueue at its next
                // fair deadline. Recomputing that deadline also examines the
                // publication under this lock. Idle, moved and scoped wakes
                // retain their normal immediate notification.
                if (waking && !expedited && target.value != x86::current_cpu().id.value &&
                    old.fair.current()) {
                    const auto window = tuning::get(tuning::scheduler_wake_defer);
                    const auto due = old.due();
                    use_timer = window && clock::common_tsc() && due != UINT64_MAX && due > now &&
                                due - now <= window;
                }
            }
        }
        if (target.value != t.fair_cpu)
            kick({t.fair_cpu});
        else {
            if (!use_timer)
                kick(target);
#if TUNIX_SCHED_WAKE_PROFILE
            else
                interactive::kick(interactive::Kick::timer);
#endif
            return;
        }
    }
    t.cpu = target;
#else
    (void)destination;
    t.cpu = placement(t);
#endif
    auto& s = scheduler_for(t.cpu.value);
    {
        QueueGuard guard(s);
#if TUNIX_KEY_LATENCY_PROFILE
        record_placement(t.cpu);
#endif
        __atomic_store_n(&t.state, State::ready, __ATOMIC_RELEASE);
#if TUNIX_SCHED_EEVDF
        if (!t.fair.owner()) {
            if (!t.fair_lease) {
                retain(t);
                t.fair_lease = true;
            }
            fair_check(fair_admit(s, t, fair_time(s)));
            t.fair_lag = 0;
            t.fair_cpu = t.cpu.value;
        }
        fair_link(s, t);
        if (wake_ticket.enrollment.source)
            s.fair.expedite(t.fair, wake_ticket);
#if TUNIX_KEY_LATENCY_PROFILE
        if (trace_latency)
            s.fair.trace_wake(t.fair);
#endif
#else
        s.policy.enqueue(t);
#endif
        __atomic_add_fetch(&s.load, 1u, __ATOMIC_RELAXED);
    }
    kick(t.cpu);
#endif
}

#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST
// Read the immutable topology in place. Each search snapshots the online count
// once so its final word and cursor wrap describe the same eligible population.
sched::Peers topology_peers(unsigned cpu, sched::PeerCursor& cursor,
                            const x86::CpuBitmap* allowed = nullptr) {
    const unsigned count = smp::online_count();
    const size_t words = count / 64 + bool(count % 64);
    return sched::peers(cpu, words, cursor, [&](size_t word, bool nearby) {
        const auto online = x86::cpu_bits(count - word * 64);
        const auto llc = x86::topology::get(cpu, word).llc;
        const auto eligible = allowed ? online & (*allowed)[word] : online;
        return eligible & (nearby ? llc : ~llc);
    });
}

sched::Peers assistance_peers() {
    auto& s = scheduler();
    const auto cpu = x86::current_cpu().id.value;
    return topology_peers(cpu, s.peers);
}

bool empty_core(unsigned cpu) {
    return x86::topology::get(cpu).core_known &&
           !__atomic_load_n(&scheduler_for(cpu).load, __ATOMIC_RELAXED) && !busy_sibling(cpu);
}

// One bounded search on entry to whole-core idle. The source owns its current
// stack. The only cross-CPU request is a destination hint and a coalesced IPI.
void request_smt_move(unsigned cpu, Scheduler& s) {
    if (s.probed_idle || tuning::get(tuning::scheduler_smt) != 2)
        return;
    const auto& home = x86::topology::get(cpu);
    if (!home.cache_known || !sibling_matches(cpu, [](unsigned) { return true; }) ||
        !empty_core(cpu))
        return;
    s.probed_idle = true;
    const auto now = clock::now();
    if (now - s.last_probe < balance_interval)
        return;
    s.last_probe = now;
    const unsigned online = smp::online_count();
    unsigned remaining = 4;
    sched::visit_peers(
        online / 64 + bool(online % 64), s.donor_cursor,
        [&](size_t word) {
            const auto group = x86::topology::get(cpu, word);
            return group.llc & ~group.siblings & x86::cpu_bits(online - word * 64);
        },
        [&](unsigned donor) {
            if (__atomic_load_n(&scheduler_for(donor).load, __ATOMIC_RELAXED) != 1 ||
                !scheduler_for(donor).running_mask.contains(cpu) || !busy_sibling(donor))
                return --remaining != 0;
            unsigned expected = UINT32_MAX;
            if (__atomic_compare_exchange_n(&scheduler_for(donor).requested_cpu, &expected, cpu,
                                            false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
                kick({donor});
            return false;
        });
}

// Source-owned push: bounded hint reads and one source queue lock. Never hold
// two queue locks or acquire a Thread lock before dropping source ownership.
void assist_push() {
    auto& s = scheduler();
    const auto now = clock::now();
    if (!__atomic_load_n(&s.mobile_ready, __ATOMIC_RELAXED) ||
        __atomic_load_n(&s.load, __ATOMIC_RELAXED) < 2) {
        s.balance_due = UINT64_MAX;
        return;
    }
    if (s.balance_due != UINT64_MAX && now < s.balance_due)
        return;
    s.balance_due = now + balance_interval;
#if TUNIX_PERF_TESTS
    ++s.statistics.assist_attempts;
#endif
    Thread* selected = nullptr;
    x86::CpuId destination = automatic_cpu;
    {
        QueueGuard guard(s);
        auto* t = s.assist_cursor ? s.assist_cursor : s.ready_head;
        const auto* first = t;
        for (unsigned budget = 0; t && budget < 4; ++budget) {
            s.assist_cursor = t->next ? t->next : s.ready_head;
#if TUNIX_PERF_TESTS
            ++s.statistics.assist_threads;
#endif
            if (t->fair_mobile && now >= t->balance_after) {
                // Rotate peers per candidate, not in lockstep with the ready
                // cursor: independent periods can repeatedly miss a restricted
                // task's only destination. Inspect one mobile candidate per pass.
                const auto cpu = x86::current_cpu().id.value;
                // Spend the load-sampling budget on eligible destinations, even
                // when the only remote candidate is in a higher affinity word.
                const auto peers = topology_peers(cpu, t->balance_peers, &t->affinity);
#if TUNIX_PERF_TESTS
                s.statistics.assist_peers += peers.count;
#endif
                unsigned best = UINT32_MAX;
                for (size_t i = 0; i < peers.count; ++i) {
                    const auto load =
                        __atomic_load_n(&scheduler_for(peers.cpus[i]).load, __ATOMIC_RELAXED);
                    const auto peer = peers.cpus[i];
                    if (!t->affinity.contains(peer))
                        continue;
                    const auto local = [cpu](unsigned target) {
                        return x86::topology::get(cpu, target / 64).llc & (1ull << (target % 64));
                    };
                    const bool better_core = load == 0 && best == 0 &&
                                             tuning::get(tuning::scheduler_smt) &&
                                             x86::topology::get(destination.value).core_known &&
                                             local(peer) && local(destination.value) &&
                                             empty_core(peer) && !empty_core(destination.value);
                    bool better_pair = false;
#if TUNIX_SCHED_TOPOLOGY
                    if (load == best && destination.value != UINT32_MAX && !better_core &&
                        local(peer) && local(destination.value) &&
                        x86::topology::get(destination.value).core_known && pairing_enabled()) {
                        const auto owner = process::id(*t->process).value;
                        better_pair = matching_sibling(peer, owner) &&
                                      (load || !empty_core(destination.value)) &&
                                      !matching_sibling(destination.value, owner);
                    }
#endif
                    if ((load < best || better_core || better_pair) &&
                        sched::useful_move(__atomic_load_n(&s.load, __ATOMIC_RELAXED), load)) {
                        best = load;
                        destination = {peers.cpus[i]};
                    }
                }
                if (destination.value != UINT32_MAX) {
                    fair_check(s.fair.extract(t->fair, fair_time(s), t->fair_lag));
                    fair_unlink(s, *t);
                    __atomic_sub_fetch(&s.load, 1u, __ATOMIC_RELAXED);
                    selected = t;
                }
                break;
            }
            t = s.assist_cursor;
            if (t == first)
                break;
        }
    }
    if (selected) {
        LockedIrq state(selected->lock);
        fair_check(!selected->on_cpu && selected->state == State::ready);
        // Affinity may have changed during the detached gap. enqueue rechecks
        // it and falls back to permitted placement while retaining the lease.
        selected->balance_after = now + balance_interval;
        enqueue(*selected, destination);
#if TUNIX_PERF_TESTS
        ++s.statistics.assist_pushes;
        const auto source =
            x86::topology::get(x86::current_cpu().id.value, selected->cpu.value / 64);
        const auto target = x86::topology::get(selected->cpu.value);
        s.statistics.assist_cross_llc += source.cache_known && target.cache_known &&
                                         !(source.llc & (1ull << (selected->cpu.value % 64)));
#endif
    }
}
#endif

#if !TUNIX_SCHED_SHARED
// Drop the run-queue lock before validating a selected thread's state.
// Taking a thread lock here would invert enqueue's established lock order.
Thread* take(unsigned cpu, bool steal, unsigned* scan_budget = nullptr) {
    auto& s = scheduler_for(cpu);
#if TUNIX_SCHED_EEVDF
    Thread* t = nullptr;
    {
        QueueGuard guard(s);
        if (!steal && !s.realtime.empty()) {
            s.realtime_budget.refresh(fair_time(s));
            if (!s.realtime_budget.exhausted() || !s.fair.ready()) {
                auto* task = s.realtime.take();
                __atomic_sub_fetch(&s.load, 1u, __ATOMIC_RELAXED);
                return static_cast<Thread::RealtimeTask*>(task)->thread;
            }
        }
        if (steal) {
#if TUNIX_SCHED_LLC_ASSIST
            fair_check(scan_budget != nullptr);
            if (__atomic_load_n(&s.mobile_ready, __ATOMIC_RELAXED) &&
                sched::useful_move(__atomic_load_n(&s.load, __ATOMIC_RELAXED),
                                   __atomic_load_n(&scheduler().load, __ATOMIC_RELAXED))) {
                t = s.assist_cursor ? s.assist_cursor : s.ready_head;
                auto* first = t;
                const auto now = clock::now();
                while (t && *scan_budget) {
                    --*scan_budget;
                    s.assist_cursor = t->next ? t->next : s.ready_head;
#if TUNIX_PERF_TESTS
                    ++scheduler().statistics.assist_threads;
#endif
                    if (t->fair_mobile && now >= t->balance_after &&
                        t->affinity.contains(x86::current_cpu().id.value)) {
                        t->balance_after = now + balance_interval;
                        break;
                    }
                    t = s.assist_cursor;
                    if (t == first || !*scan_budget) {
                        t = nullptr;
                        break;
                    }
                }
            }
#else
            (void)scan_budget;
            for (t = s.ready_head; t; t = t->next)
                if (t->affinity.contains(x86::current_cpu().id.value) &&
                    !__atomic_load_n(&t->migration_pins, __ATOMIC_RELAXED))
                    break;
#endif
            if (t)
                fair_check(s.fair.extract(t->fair, fair_time(s), t->fair_lag));
        } else {
            sched::FairTask* selected;
#if TUNIX_SCHED_WORKLOAD_GROUPS
            const auto now = fair_time(s);
            const auto protection = tuning::get(tuning::scheduler_protection);
            fair_check(s.fair.begin(now, selected, protection));
            if (selected) {
                const auto path = process::workload_path(*fair_thread(selected)->process);
                if (!s.fair.matches(*selected, path)) {
                    // Repair a pending edit without charging phantom execution.
                    // Let dispatch progress if another edit races this repair.
                    fair_check(s.fair.stop(now, sched::FairStop::ready));
                    fair_check(s.fair.relocate(*selected, now, path));
                    fair_check(s.fair.begin(now, selected, protection));
                }
            }
#else
            fair_check(
                s.fair.begin(fair_time(s), selected, tuning::get(tuning::scheduler_protection)));
#endif
            t = fair_thread(selected);
        }
        if (t) {
            fair_unlink(s, *t);
            __atomic_sub_fetch(&s.load, 1u, __ATOMIC_RELAXED);
        }
    }
    if (steal && t)
        kick({cpu});
    return t;
#else
    (void)scan_budget;
    QueueGuard guard(s);
    auto* t = steal ? s.policy.steal(x86::current_cpu().id.value) : s.policy.pick_next();
    if (t)
        __atomic_sub_fetch(&s.load, 1u, __ATOMIC_RELAXED);
    return t;
#endif
}

#endif

#if TUNIX_SCHED_EEVDF
bool fair_preempt(bool dispatch = false) {
    auto& s = scheduler();
    bool preempt;
    {
        QueueGuard guard(s);
        sched::FairDecision decision;
        const auto now = fair_time(s);
        auto* t = s.current;
        const bool realtime = t && t->realtime.priority();
        if (realtime) {
            if (!dispatch) {
                t->realtime.charge(now - s.realtime_start, realtime_quantum_ns);
                s.realtime_budget.charge(s.realtime_start, now);
            } else
                s.realtime_budget.refresh(now);
            s.realtime_start = now;
        } else {
            if (!s.realtime.empty()) {
                s.realtime_budget.refresh(now);
#if TUNIX_KEY_LATENCY_PROFILE
                if (!s.realtime_budget.exhausted())
                    s.fair.trace_realtime(now);
#endif
            }
            fair_check(s.fair.observe(now, decision));
        }
        if (realtime) {
            const auto rt = sched::realtime_decision(s.realtime, &t->realtime, realtime_quantum_ns);
            decision.preempt = rt.preempt;
            decision.after_ns = rt.after_ns;
            if (s.fair.ready()) {
                const auto exhaust = s.realtime_budget.exhaust_after(now);
                if (exhaust < decision.after_ns)
                    decision.after_ns = exhaust;
                decision.preempt |= !exhaust;
#if TUNIX_KEY_LATENCY_PROFILE
                if (!decision.preempt)
                    s.fair.trace_realtime(now);
#endif
            }
        } else if (!s.realtime.empty()) {
            if (s.realtime_budget.exhausted()) {
                const auto replenish = s.realtime_budget.replenish_after(now);
                if (replenish < decision.after_ns)
                    decision.after_ns = replenish;
            } else {
                decision.preempt = true;
                decision.after_ns = 0;
            }
        }
#if TUNIX_PERF_TESTS
        ++s.statistics.policy_checks;
        s.statistics.policy_preempts += decision.preempt;
        s.statistics.dispatch_preempts += dispatch && decision.preempt;
        s.statistics.short_events += decision.after_ns > 0 && decision.after_ns < 50000;
#endif
        auto due = decision.after_ns < UINT64_MAX - now ? now + decision.after_ns : UINT64_MAX;
#if TUNIX_SCHED_LLC_ASSIST
        const bool demand = !realtime && __atomic_load_n(&s.mobile_ready, __ATOMIC_RELAXED) &&
                            __atomic_load_n(&s.load, __ATOMIC_RELAXED) > 1;
        if (!demand)
            s.balance_due = UINT64_MAX;
        else if (s.balance_due == UINT64_MAX)
            s.balance_due = now + balance_interval;
        const bool balance = demand && now >= s.balance_due;
        due = sched::balance_event(s.balance_due, due);
#if TUNIX_PERF_TESTS
        s.statistics.balance_expiries += balance && !dispatch;
#endif
#endif
        s.set_due(due);
        const bool forced = __atomic_exchange_n(&s.force_reschedule, false, __ATOMIC_ACQ_REL);
        // Before worker startup, only the idle continuation can deliver timer
        // callbacks. Fairness must not suppress that required handoff.
        preempt = decision.preempt || forced ||
                  (!worker_started() && x86::current_cpu().deferred.pending());
#if TUNIX_SCHED_LLC_ASSIST
        preempt |= balance ||
                   (!realtime && __atomic_load_n(&s.requested_cpu, __ATOMIC_ACQUIRE) != UINT32_MAX);
#endif
        if (t && !__atomic_load_n(&t->migration_pins, __ATOMIC_RELAXED) &&
            !t->affinity.contains(x86::current_cpu().id.value))
            preempt = true;
    }
    timer::refresh();
    return preempt;
}
#endif

void reschedule_interrupt(x86::InterruptFrame&) {
#if TUNIX_PERF_TESTS
    ++scheduler().statistics.received_ipis;
#endif
    __atomic_store_n(&scheduler().ipi_pending, false, __ATOMIC_RELEASE);
    preempt::request();
}

// A new thread reaches this trampoline through a synthetic switch frame.
// Returning from its function retires execution through the idle continuation.
[[noreturn]] void enter() {
    x86::enable_interrupts();
    auto* t = current();
    t->function(t->context);
    exit_current();
}
}

[[noreturn]] void exit_current() {
    auto* t = current();
    if (!preempt::can_block())
        debug::panic("thread", "exit in atomic context");
    x86::disable_interrupts();
    {
        LockedIrq guard(t->lock);
        __atomic_store_n(&t->state, State::dead, __ATOMIC_RELEASE);
    }
    x86_switch_context(&t->machine, &scheduler().idle);
    debug::panic("thread", "returned to exited thread");
}

// BSP prepares AP mappings before SIPI: AP startup cannot wait for a TLB
// acknowledgment from the BSP while it is polling with interrupts masked.
bool prepare_secondary_schedulers(size_t count) {
#if TUNIX_SCHED_SHARED
    if (!prepare_shared_domains(count))
        return false;
#endif
#if TUNIX_SCHED_WAKE_PROFILE
    if (!interactive::prepare(count))
        return false;
#endif
    if (!prepare_realtime_waiters(count) || (count && !secondary_schedulers.allocate(count)))
        return false;
#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST
    for (size_t cpu = 0; cpu <= count; ++cpu)
        if (!scheduler_for(cpu).running_mask.configure(count + 1))
            return false;
#endif
    return true;
}

void prepare_cpu_shadows(x86::CpuLocal& cet_cpu) {
    auto& s = scheduler_for(cet_cpu.id.value);
    if (s.idle_shadow.base)
        return;
    // Prepare AP idle backing on the BSP before SIPI. AP startup cannot
    // allocate a virtual mapping that needs acknowledgement from the BSP.
    s.idle.image = memory::allocate(x86::xstate::bytes(), 64);
    if (!s.idle.image)
        debug::panic("xstate", "idle state allocation failed");
    for (unsigned i = 0; i < 5; ++i) {
        auto allocation = memory::allocate_pages(i == 0 ? 8 : 4, true);
        if (!allocation.base)
            debug::panic("cet", "CPU shadow allocation failed");
        auto top = uintptr_t(allocation.base) + allocation.count * 4096 - 8;
        *reinterpret_cast<uint64_t*>(top) = top; // Available supervisor token.
        if (!memory::seal_shadow_pages(allocation))
            debug::panic("cet", "CPU shadow protection failed");
        if (i == 0) {
            s.idle_shadow = allocation;
            cet_cpu.kernel_shadow_top = top;
        } else if (i == 1) {
            cet_cpu.entry_shadow_top = top;
        } else {
            cet_cpu.interrupt_ssp[i - 1] = top;
        }
    }
}

void initialize_local() {
    process::initialize_accounting(x86::current_cpu().id.value, clock::now());
    x86::current_cpu().handlers[apic::call_vector] = reschedule_interrupt;
    auto& s = scheduler();
    s.idle_top = x86::current_cpu().tss.rsp[0];
    s.idle.cr3 = memory::kernel_root();
    auto& cet_cpu = x86::current_cpu();
    if (!s.idle_shadow.base)
        prepare_cpu_shadows(cet_cpu);
    x86::wrmsr(0x6a8, uintptr_t(cet_cpu.interrupt_ssp));
    x86::xstate::initialize_image(s.idle.image);
    const auto& cpu = x86::current_cpu();
    const auto& caps = cpu.capabilities;
#if TUNIX_SCHED_SHARED
    if (!cpu.id.value)
        shared_initialize(0);
#endif
    KLOG(info, "scheduler", "policy=%s protect-ns=%u",
         TUNIX_SCHED_SHARED  ? "eevdf-shared"
         : TUNIX_SCHED_EEVDF ? (TUNIX_SCHED_LLC_ASSIST ? "eevdf-llc" : "eevdf-local")
                             : "fifo",
         uint64_t((TUNIX_SCHED_EEVDF || TUNIX_SCHED_SHARED) ? TUNIX_SCHED_PROTECT_NS : 0));
    KLOG(info, "cpu", "PCID=%u CLFLUSHOPT=%u PREFETCHW=%u idle=%s", uint64_t(cpu.pcid_mode),
         uint64_t(caps.clflushopt), uint64_t(caps.prefetchw),
         TUNIX_MONITOR_IDLE && caps.arat && (caps.mwait || caps.mwaitx)
             ? (caps.mwait ? "MONITOR/MWAIT" : "MONITORX/MWAITX")
             : "HLT");
}

Thread* current() {
    x86::IrqGuard guard;
    return scheduler().current;
}

uintptr_t stack_base_for(uintptr_t address) {
    const auto* t = scheduler().current;
    if (!t)
        return 0;
    const auto base = uintptr_t(t->allocation.base);
    return address >= base && address - base < t->allocation.count * 4096 ? base : 0;
}

Id id(const Thread& t) {
    return t.identity;
}

process::Process& owner(const Thread& t) {
    return *t.process;
}

void retain(Thread& t) {
    auto n = __atomic_load_n(&t.references, __ATOMIC_RELAXED);
    do {
        if (!n || n == UINT32_MAX)
            debug::panic("thread", "invalid retain");
    } while (!__atomic_compare_exchange_n(&t.references, &n, n + 1, false, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
}

void release(Thread& t) {
    auto n = __atomic_load_n(&t.references, __ATOMIC_RELAXED);
    do {
        if (n <= 1)
            debug::panic("thread", "owning reference requires reap");
    } while (!__atomic_compare_exchange_n(&t.references, &n, n - 1, false, __ATOMIC_RELEASE,
                                          __ATOMIC_RELAXED));
}

Thread* create(Function function, void* context, x86::CpuId cpu) {
    return create(process::kernel_process(), function, context, cpu);
}

static size_t base_admission_cost() {
    const size_t state_pages = (x86::xstate::bytes() + 4095) / 4096;
    size_t affinity_bytes = secondary_schedulers.size / 64 * (2 * sizeof(uint64_t));
#if TUNIX_SCHED_SHARED
    affinity_bytes += (largest_shared_domain - 1) / 64 * sizeof(uint64_t);
#endif
    return sizeof(Thread) + affinity_bytes + (24 + state_pages + 3) * 4096;
}

size_t admission_cost() {
    auto cost = base_admission_cost();
#if TUNIX_SCHED_WORKLOAD_GROUPS
    cost += sched::WorkloadPath::levels * sizeof(sched::FairLane);
#endif
    return cost;
}

static size_t admission_cost(const process::Process& process) {
    return process::origin(process) == task_resource::Origin::user ? admission_cost()
                                                                   : base_admission_cost();
}

// Reserve admission before preparing object storage, stacks and state.
// Publish it to a run queue only after all execution state and ownership exist.
static Thread* prepare(process::Process& owner, Function function, void* context, x86::CpuId cpu,
                       bool runnable, task_resource::Error* error = nullptr,
                       unsigned failure_point = 0) {
    // Test injection is local to this creation, never shared with other CPUs.
    const auto fail = [failure_point](unsigned step) {
        return TUNIX_SELF_TESTS && failure_point == step;
    };
    x86::IrqGuard guard;
    if (error)
        *error = task_resource::Error::invalid;
    if (!function || x86::current_cpu().interrupt_depth || in_deferred() || preempt::depth())
        return nullptr;
    const bool automatic = cpu.value == UINT32_MAX;
    if (!automatic && (cpu.value > secondary_schedulers.size ||
                       (cpu.value && x86::cpu_at(cpu).id.value != cpu.value)))
        return nullptr;
    task_resource::Ticket charge;
    auto failure = task_resource::reserve(charge, task_resource::Kind::thread,
                                          process::origin(owner), admission_cost(owner));
    if (error)
        *error = failure;
    if (failure != task_resource::Error::none)
        return nullptr;
    if (error)
        *error = task_resource::Error::memory;
    auto* storage = fail(1) ? nullptr : memory::allocate(sizeof(Thread), alignof(Thread));
    if (!storage)
        return nullptr;
    auto* result = new (storage) Thread;
    auto& t = *result;
    t.state = State::constructing;
    t.identity = {charge.identity()};
    bool scheduling_ready = true;
#if TUNIX_SCHED_EEVDF
    fair_check(t.fair.initialize(t.identity.value, 1024, tuning::get(tuning::scheduler_request)));
#elif TUNIX_SCHED_SHARED
    t.shared.thread = &t;
    scheduling_ready = t.shared.initialize(t.identity.value, 1024, 5000000, largest_shared_domain);
#endif
#if TUNIX_SCHED_WORKLOAD_GROUPS
    const bool needs_credits = process::origin(owner) == task_resource::Origin::user;
    const bool funded = needs_credits && fund_lanes();
    scheduling_ready &= !needs_credits || funded;
#endif
    if (scheduling_ready && t.affinity.configure(secondary_schedulers.size + 1) &&
        t.affinity_restore.configure(secondary_schedulers.size + 1) && !fail(2))
        t.allocation = memory::allocate_pages(16, true);
    if (t.allocation.base && !fail(3))
        t.extended_state = memory::allocate_pages((x86::xstate::bytes() + 4095) / 4096);
    if (!t.extended_state.base) {
        if (t.allocation.base && !memory::free_pages(t.allocation))
            debug::panic("thread", "stack rollback failed");
#if TUNIX_SCHED_WORKLOAD_GROUPS
        if (funded)
            drop_lane_credits(sched::WorkloadPath::levels);
#endif
        t.~Thread();
        if (!memory::deallocate(&t))
            debug::panic("thread", "construction rollback failed");
        return nullptr;
    }
    if (!fail(4))
        t.shadow = memory::allocate_pages(8, true);
    if (t.shadow.base) {
        const auto top = uintptr_t(t.shadow.base) + t.shadow.count * 4096 - 8;
        auto* words = reinterpret_cast<uint64_t*>(top);
        words[-1] = uintptr_t(enter);
        words[-2] = (top - 8) | 1; // RSTORSSP token; RET consumes enter().
        t.machine.kernel_ssp = top - 16;
        if (fail(5) || !memory::seal_shadow_pages(t.shadow)) {
            if (!memory::free_pages(t.shadow))
                debug::panic("thread", "shadow rollback failed");
            t.shadow = {};
        }
    }
    if (!t.shadow.base) {
        if (!memory::free_pages(t.extended_state) || !memory::free_pages(t.allocation))
            debug::panic("thread", "state rollback failed");
#if TUNIX_SCHED_WORKLOAD_GROUPS
        if (funded)
            drop_lane_credits(sched::WorkloadPath::levels);
#endif
        t.~Thread();
        if (!memory::deallocate(&t))
            debug::panic("thread", "construction rollback failed");
        return nullptr;
    }
    t.machine.image = t.extended_state.base;
    t.machine.cr3 = memory::kernel_root();
    x86::xstate::initialize_image(t.machine.image);
    process::attach(owner, t);
    t.function = function;
    t.context = context;
    t.cpu = automatic ? x86::current_cpu().id : cpu;
    t.affinity.store(0, 0);
    if (automatic) {
        unsigned remaining = smp::online_count();
        for (size_t word = 0; remaining; ++word) {
            t.affinity.store(word, x86::cpu_bits(remaining));
            remaining -= remaining < 64 ? remaining : 64;
        }
    } else
        t.affinity.set(cpu.value);
    auto* stack = reinterpret_cast<uintptr_t*>(static_cast<uint8_t*>(t.allocation.base) +
                                               t.allocation.count * 4096);

    // Match context_switch.S: six callee-saved registers, a return address
    // into enter(), and a sentinel that preserves the entry stack alignment.
    *--stack = 0;
    *--stack = reinterpret_cast<uintptr_t>(enter);
    for (unsigned i = 0; i < 6; ++i)
        *--stack = 0;
    t.machine.stack = reinterpret_cast<uintptr_t>(stack);
    t.charge = static_cast<task_resource::Ticket&&>(charge);
    t.charge.commit();
    if (error)
        *error = task_resource::Error::none;
    if (runnable) {
        LockedIrq state(t.lock);
        enqueue(t);
    }
    return &t;
}

Thread* create(process::Process& owner, Function function, void* context, x86::CpuId cpu,
               task_resource::Error* error) {
    return prepare(owner, function, context, cpu, true, error);
}

Thread* create_suspended(process::Process& owner, Function function, void* context,
                         task_resource::Error* error) {
    return prepare(owner, function, context, automatic_cpu, false, error);
}

bool start(Thread& t) {
    LockedIrq state(t.lock);
    if (t.state != State::constructing)
        return false;
    enqueue(t);
    return true;
}

#if TUNIX_SCHED_EEVDF
// With the thread lock held, the local runner can change its accounting
// class without parking its stack. A competing task needs ordinary selection
// so its priority, queue position and bandwidth eligibility take effect.
static bool apply_current_priority(Thread& task, Scheduling requested) {
    auto& s = scheduler();
    if (s.current != &task || !task.on_cpu || task.state != State::running ||
        task.schedule_pending || (!task.migration_pins && !task.affinity.contains(task.cpu.value)))
        return false;

    bool refresh_timer;
    {
        QueueGuard queue(s);
        if (s.fair.ready() || !s.realtime.empty())
            return false;

        const auto now = fair_time(s);
        if (task.realtime.priority()) {
            s.realtime_budget.charge(s.realtime_start, now);
            if (task.realtime.charge(now - s.realtime_start, realtime_quantum_ns))
                task.realtime.renew();
        } else {
            fair_check(task.fair_lease && s.fair.detach_current(task.fair, now, task.fair_lag));
            task.fair_lease = false;
            release(task);
        }

        if (requested.policy == Policy::other) {
            fair_check(task.realtime.deactivate());
            retain(task);
            task.fair_lease = true;
            task.fair_cpu = task.cpu.value;
            fair_check(fair_admit(s, task, now));
            task.fair_lag = 0;
            sched::FairTask* selected = nullptr;
            fair_check(s.fair.begin(now, selected, tuning::get(tuning::scheduler_protection)) &&
                       selected == &task.fair);
        } else {
            fair_check(
                task.realtime.configure(realtime_policy(requested.policy), requested.priority));
            s.realtime_start = now;
        }

        refresh_timer = s.due() != UINT64_MAX;
        s.set_due(UINT64_MAX);
#if TUNIX_SCHED_LLC_ASSIST
        s.balance_due = UINT64_MAX;
        s.publish_running_mask(task.migration_pins || requested.priority ? nullptr
                                                                         : &task.affinity);
#endif
    }
    if (refresh_timer)
        timer::refresh();
    return true;
}

// The thread lock serializes configured policy and priority sources. The
// run queue lock owns placement while the task remains linked.
static void request_schedule_locked(Thread& task, sched::RealtimeChange order) {
    const auto requested = effective_schedule(task);
    task.schedule_pending = true;
    task.schedule_order = order;

    auto& source = scheduler_for(task.cpu.value);
    if (task.on_cpu) {
        // Apply on the owner CPU after accounting stops on the old class.
        __atomic_store_n(&source.force_reschedule, true, __ATOMIC_RELEASE);
        kick(task.cpu);
        return;
    }
    if (task.state == State::ready) {
        bool removed = false;
        {
            QueueGuard queue(source);
            if (task.realtime.queued()) {
                if (requested.policy != Policy::other) {
                    const auto policy = realtime_policy(requested.policy);
                    const auto change = order == sched::RealtimeChange::priority_only &&
                                                policy != task.realtime.policy()
                                            ? sched::RealtimeChange::policy_and_priority
                                            : order;
                    fair_check(
                        source.realtime.change(task.realtime, policy, requested.priority, change));
                    task.schedule_pending = false;
                } else
                    removed = source.realtime.remove(task.realtime);
            } else if (fair_owns(source, task) && task.fair.state() == sched::FairState::ready) {
                fair_unlink(source, task);
                fair_check(source.fair.extract(task.fair, fair_time(source), task.fair_lag));
                removed = true;
            }
            if (removed)
                __atomic_sub_fetch(&source.load, 1u, __ATOMIC_RELAXED);
        }
        if (removed) {
            apply_schedule_offstack(task);
            enqueue(task);
        } else if (!task.schedule_pending)
            kick(task.cpu);
        // A selector that has already removed the task applies the request
        // when it takes the thread lock, before resuming the saved stack.
        return;
    }
    apply_schedule_offstack(task);
}
#endif

void set_fair_weight(Thread& task, uint32_t weight) {
#if TUNIX_SCHED_EEVDF
    LockedIrq guard(task.lock);
    if (task.state == State::free || task.state >= State::dead)
        return;
    auto& queue = scheduler_for(task.fair_cpu);
    bool reconsider = false;
    {
        QueueGuard lock(queue);
        if (task.fair.account().weight() == weight)
            return;
        if (task.fair.owner()) {
            fair_check(fair_owns(queue, task));
            fair_check(queue.fair.reweight(task.fair, fair_time(queue), weight));
            reconsider = task.fair.state() == sched::FairState::ready ||
                         task.fair.state() == sched::FairState::running;
        } else {
            fair_check(task.fair.detached_weight(weight));
        }
    }
    if (reconsider)
        kick({task.fair_cpu});
#else
    (void)task;
    (void)weight;
#endif
}

long set_latency_hint(Thread& task, unsigned hint) {
#if TUNIX_SCHED_EEVDF
    LockedIrq guard(task.lock);
    if (task.state == State::free || task.state >= State::dead)
        return -TU_ESRCH;
    auto& queue = scheduler_for(task.fair_cpu);
    QueueGuard lock(queue);
    const auto policy = static_cast<tunix_latency_hint>(hint);
    if (task.fair.owner())
        fair_check(queue.fair.set_latency(task.fair, fair_time(queue), policy));
    else
        task.fair.latency_hint(policy);
#else
    (void)task;
    (void)hint;
#endif
    return 0;
}

long get_latency_hint(Thread& task) {
#if TUNIX_SCHED_EEVDF
    LockedIrq guard(task.lock);
    return task.state == State::free || task.state >= State::dead ? -TU_ESRCH
                                                                  : long(task.fair.latency_hint());
#else
    (void)task;
    return 0;
#endif
}

long get_scheduling(Thread& task, Scheduling& result) {
    LockedIrq guard(task.lock);
    if (task.state == State::free || task.state == State::dead || task.state == State::retired)
        return -TU_ESRCH;
#if TUNIX_SCHED_EEVDF
    result = task.scheduling;
#else
    result = {};
#endif
    return 0;
}

long set_scheduling(Thread& task, Scheduling requested, SchedulingChange change) {
    LockedIrq guard(task.lock);
    if (task.state == State::free || task.state == State::dead || task.state == State::retired)
        return -TU_ESRCH;
#if TUNIX_SCHED_EEVDF
    const auto previous = task.scheduling;
#else
    constexpr Scheduling previous{};
#endif
    if (change != SchedulingChange::policy_and_priority)
        requested.policy = previous.policy;
    switch (requested.policy) {
    case Policy::other:
        if (requested.priority)
            return -TU_EINVAL;
        break;
    case Policy::fifo:
    case Policy::round_robin:
        if (requested.priority < sched::RealtimeEntity::min_priority ||
            requested.priority > sched::RealtimeEntity::max_priority)
            return -TU_EINVAL;
        break;
    default:
        return -TU_EINVAL;
    }

#if TUNIX_SCHED_EEVDF
    const bool thread_priority_change = change == SchedulingChange::thread_priority;
    if (task.worker)
        return -TU_EPERM;
    if (requested.policy == previous.policy && requested.priority == previous.priority &&
        (thread_priority_change || requested.policy == Policy::other))
        return 0;
    const auto old_effective = effective_schedule(task);
    task.scheduling = requested;
    if (!task.priority_floor || !same_schedule(old_effective, effective_schedule(task))) {
        using enum sched::RealtimeChange;
        const auto order = task.priority_floor      ? effective
                           : thread_priority_change ? priority_only
                                                    : policy_and_priority;
        request_schedule_locked(task, order);
    }
    return 0;
#else
    return requested.policy == Policy::other ? 0 : -TU_ENOTSUP;
#endif
}

long update_priority(Thread& task, PrioritySource& source, unsigned priority) {
#if TUNIX_SCHED_EEVDF
    LockedIrq guard(task.lock);
    if (priority > sched::RealtimeEntity::max_priority ||
        (source.target_ && source.target_ != &task))
        return -TU_EINVAL;
    const bool alive =
        task.state != State::free && task.state != State::dead && task.state != State::retired;
    if (priority && (!alive || task.worker))
        return alive ? -TU_EPERM : -TU_ESRCH;
    if (!source.target_ && !priority)
        return 0;
    if (source.target_ && priority &&
        priority == sched::RealtimeEntity::max_priority - unsigned(source.node_.key >> 64))
        return 0;

    const auto previous = effective_schedule(task);
    if (source.target_)
        fair_check(task.priority_sources.remove(source.node_));
    source.target_ = nullptr;
    if (priority) {
        // Highest priority sorts first. The source address disambiguates
        // equal contributions without allocating capacity or scanning owners.
        using Rank = unsigned __int128;
        const auto rank = sched::RealtimeEntity::max_priority - priority;
        const Rank key = (Rank(rank) << 64) | reinterpret_cast<uintptr_t>(&source);
        fair_check(task.priority_sources.insert(source.node_, key, &source));
        source.target_ = &task;
    }
    const auto* first = task.priority_sources.lower_bound(0);
    task.priority_floor =
        first ? sched::RealtimeEntity::max_priority - unsigned(first->key >> 64) : 0;
    const auto requested = effective_schedule(task);
    if (alive && !same_schedule(previous, requested) && !apply_current_priority(task, requested))
        request_schedule_locked(task, sched::RealtimeChange::effective);
    return 0;
#else
    (void)task;
    (void)source;
    return priority ? -TU_ENOTSUP : 0;
#endif
}

unsigned effective_priority(Thread& task) {
#if TUNIX_SCHED_EEVDF
    LockedIrq guard(task.lock);
    return effective_schedule(task).priority;
#else
    (void)task;
    return 0;
#endif
}

#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
bool initial_weight(Thread& t, uint32_t weight) {
    LockedIrq guard(t.lock);
    if (t.state != State::constructing || !weight || weight > 65536)
        return false;
#if TUNIX_SCHED_EEVDF
    return t.fair.initialize(t.identity.value, weight, tuning::get(tuning::scheduler_request));
#elif TUNIX_SCHED_SHARED
    return t.shared.initialize(t.identity.value, weight, 5000000);
#else
    return weight == 1024;
#endif
}
#endif

void notify(Thread& t) {
    LockedIrq guard(t.lock);
#if TUNIX_SCHED_SHARED
    shared_notify(t);
    return;
#endif
#if TUNIX_SCHED_EEVDF
    __atomic_store_n(&scheduler_for(t.cpu.value).force_reschedule, true, __ATOMIC_RELEASE);
#endif
    kick(t.cpu); // Running CPU-bound users need an IPI even with no timer due.
}

bool cancel(Thread& t) {
    {
        LockedIrq guard(t.lock);
        if (t.state != State::constructing)
            return false;
        unsigned expected = 2;
        if (!__atomic_compare_exchange_n(&t.references, &expected, 1u, false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_RELAXED))
            return false;
        t.charge.retire();
        __atomic_store_n(&t.state, State::retired, __ATOMIC_RELEASE);
    }
    return reap(t);
}

// The suspended thread retains its entire call/IRQ frame on its own stack.
// Only the resumed idle continuation can safely requeue that saved stack.
static void reschedule(bool voluntary) {
    const auto flags = x86::irq_save();
    auto& s = scheduler();
    auto* t = s.current;
    if (!t || preempt::depth() || x86::current_cpu().interrupt_depth)
        debug::panic("thread", "atomic reschedule");
    {
        LockedIrq guard(t->lock);
#if TUNIX_SCHED_EEVDF
        if (t->realtime.priority())
            t->realtime_yield = voluntary;
#else
        (void)voluntary;
#endif
        __atomic_store_n(&t->state, State::yielding, __ATOMIC_RELEASE);
    }
    x86_switch_context(&t->machine, &s.idle);
    x86::irq_restore(flags);
}

void reschedule() {
    reschedule(false);
}

void yield() {
    if (!preempt::can_block())
        debug::panic("thread", "yield in atomic context");
    reschedule(true);
}

void reschedule_if_needed() {
#if TUNIX_SCHED_SHARED
    x86::IrqGuard guard;
    if (!shared_preempt())
        return;
#elif TUNIX_SCHED_EEVDF
    x86::IrqGuard guard;
    if (!fair_preempt())
        return;
#endif
    reschedule();
}

#if TUNIX_SCHED_EEVDF
static uint64_t handoff_ticks() {
    const auto ns = tuning::get(tuning::scheduler_handoff_ns);
    return ns ? clock::common_tsc_frequency() * ns / 1000000000 : 0;
}
#endif

#if TUNIX_SCHED_EEVDF || TUNIX_SCHED_WAKE_PROFILE
// Load is a routing hint. The caller holds the thread lock and enqueue revalidates affinity.
static bool cpu_has_runnable(unsigned cpu) {
    return __atomic_load_n(&scheduler_for(cpu).load, __ATOMIC_RELAXED) != 0;
}

static x86::CpuId idle_wake_target(const Thread& t) {
    const auto home = x86::topology::get(t.cpu.value);
    if (!home.core_known || !home.cache_known)
        return automatic_cpu;
    return {sched::idle_peer_core(
        smp::online_count(),
        [&](unsigned word) {
            const auto group = x86::topology::get(t.cpu.value, word);
            return t.affinity[word] & group.llc & ~group.siblings;
        },
        [](unsigned cpu, unsigned word) { return x86::topology::get(cpu, word).siblings; },
        cpu_has_runnable)};
}
#endif

// A wake can race parking before the old stack stops executing. Record
// wake intent in that case; do not publish an active stack to another CPU.
void wake_locked(Thread& t, [[maybe_unused]] WakePlacement placement) {
    if (__atomic_load_n(&t.state, __ATOMIC_ACQUIRE) != State::sleeping)
        debug::panic("wait", "wake of non-waiting thread");
#if TUNIX_SCHED_WAKE_PROFILE
    t.profile_pending = clock::now();
#endif
#if TUNIX_KEY_LATENCY_PROFILE
    t.profile_latency_enqueue = t.wake_enrollment.source != nullptr;
    t.profile_placed = 0;
#endif
    x86::CpuId target = automatic_cpu;
#if TUNIX_SCHED_WAKE_PROFILE || TUNIX_SCHED_EEVDF
    unsigned mode = 0;
#if TUNIX_SCHED_EEVDF
    if (!t.timed_park && !t.realtime.priority()) {
        mode = tuning::get(tuning::scheduler_idle_wake);
        // RPC clients and workers may otherwise keep exchanging the same
        // occupied CPU while idle peers have nothing runnable to steal.
        if (!mode && placement != WakePlacement::ordinary)
            mode = 1;
    }
#endif
    if (TUNIX_SCHED_WAKE_PROFILE || mode) {
        const bool movable = !t.on_cpu && t.migration_pins == 1;
        const bool busy = movable && cpu_has_runnable(t.cpu.value);
        const auto idle = busy ? idle_wake_target(t) : automatic_cpu;
#if TUNIX_SCHED_WAKE_PROFILE
        auto& row = interactive::wake_sample(t.timed_park);
        ++row.total;
        row.movable += movable;
        row.busy_owner += busy;
        row.idle_core += idle.value != automatic_cpu.value;
#endif
#if TUNIX_SCHED_EEVDF
        if (mode)
            target = idle;
#if TUNIX_SCHED_LLC_ASSIST && TUNIX_SCHED_TOPOLOGY
        // A pair can otherwise exchange the same CPU indefinitely. Probe
        // one additional cache domain only for an off-stack stream waiter
        // that has already seen a burst and shares the caller's busy CPU.
        if (mode && busy && placement == WakePlacement::stream &&
            target.value == automatic_cpu.value && t.cpu.value == x86::current_cpu().id.value &&
            t.handoff.active(clock::tsc(), handoff_ticks()) &&
            x86::topology::get(t.cpu.value).cache_known) {
            const auto candidates =
                topology_peers(t.cpu.value, scheduler().stream_peers, &t.affinity);
            for (size_t i = 0; i < candidates.count; ++i) {
                if (empty_core(candidates.cpus[i])) {
                    target = {candidates.cpus[i]};
                    break;
                }
            }
        }
#endif
        if (mode == 2 && movable && !busy) {
            // An idle logical CPU can still share a core with runnable work.
            const auto home = x86::topology::get(t.cpu.value);
            if (home.core_known && home.cache_known && busy_sibling(t.cpu.value)) {
                const auto now = clock::now();
                if (now >= t.smt_wake_after) {
                    target = idle_wake_target(t);
                    // Keep a recent wake migration warm for at least one load
                    // balancing interval. Ordinary affinity still takes priority.
                    if (target.value != automatic_cpu.value)
                        t.smt_wake_after = now + smt_wake_interval;
                }
            }
        }
        if (target.value != automatic_cpu.value) {
            // No callback owns this stack. Transfer the wait's only pin before
            // publishing it, and tell resumed cleanup that it has been released.
            __atomic_sub_fetch(&t.migration_pins, 1u, __ATOMIC_RELAXED);
            t.wait_pin_released = true;
        }
#endif
    }
#endif
#if TUNIX_PERF_TESTS
    // Capture notification, including the on-stack park race. Do not replace
    // this with enqueue time: publication may wait for the old stack to stop.
    if (!t.wake_timed) {
        t.wake_since = clock::now();
        t.wake_timed = true;
    }
#endif
    if (t.on_cpu)
        t.wake_pending = true;
    else
        enqueue(t, target);
}

void park_current() {
    auto& s = scheduler();
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    ++s.current->parks;
#endif
#if TUNIX_SCHED_WAKE_PROFILE
    s.current->record(TU_IPC_PARKS);
#endif
    x86_switch_context(&s.current->machine, &s.idle);
}

bool sleep_until(uint64_t deadline) {
    if (!preempt::can_block())
        return false;
    return current()->sleep_queue.wait([](void*) { return false; }, nullptr, deadline) ==
           WaitResult::timed_out;
}

// Run at most one thread, returning on its yield, wait, or exit. The
// continuation below the switch owns publication of the old stack's state.
bool run_one() {
    x86::IrqGuard guard;
    auto& s = scheduler();
    if (s.current || x86::current_cpu().draining_work || x86::current_cpu().interrupt_depth ||
        preempt::depth())
        return false;
    if (!worker_started() && x86::current_cpu().deferred.pending())
        return false;
#if TUNIX_SCHED_SHARED
    shared_assist();
    auto* t = shared_take();
#elif TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST
    assist_push();
    auto* t = take(x86::current_cpu().id.value, false);
    if (!t) {
        const auto peers = assistance_peers();
        for (size_t i = 0; i < peers.count; ++i) {
            const auto cpu = peers.cpus[i];
#if TUNIX_PERF_TESTS
            ++s.statistics.assist_peers;
#endif
            if (!__atomic_load_n(&scheduler_for(cpu).mobile_ready, __ATOMIC_RELAXED))
                continue;
#if TUNIX_PERF_TESTS
            ++s.statistics.steal_probes;
#endif
            // Reserve a probe for each selected peer, including the outside
            // LLC peer. A long local queue cannot consume its scan budget.
            unsigned scan_budget = i + 1 == peers.count ? 2 : 1;
            if ((t = take(cpu, true, &scan_budget))) {
#if TUNIX_PERF_TESTS
                ++s.statistics.steals;
#endif
                break;
            }
        }
    }
#else
    auto* t = take(x86::current_cpu().id.value, false);
    if (!t)
        for (unsigned i = 0; i < smp::online_count(); ++i) {
            if (i != x86::current_cpu().id.value) {
#if TUNIX_PERF_TESTS
                ++s.statistics.steal_probes;
#endif
                if ((t = take(i, true))) {
#if TUNIX_PERF_TESTS
                    ++s.statistics.steals;
#endif
                    break;
                }
            }
        }
#endif
    if (!t) {
#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST
        request_smt_move(x86::current_cpu().id.value, s);
#endif
        return false;
    }
    {
        LockedIrq state(t->lock);
        if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != State::ready || t->on_cpu)
            debug::panic("scheduler", "invalid dequeue state");
#if TUNIX_SCHED_EEVDF
        if (t->schedule_pending) {
            if (t->fair.state() == sched::FairState::running) {
                QueueGuard queue(s);
                fair_check(s.fair.stop(fair_time(s), sched::FairStop::ready));
                // Remove the selected entity before its ready index can be
                // observed even though its thread is off the physical queue.
                fair_check(s.fair.extract(t->fair, fair_time(s), t->fair_lag));
            }
            apply_schedule_offstack(*t);
            enqueue(*t);
            return true;
        }
#endif
        if (!t->affinity.contains(x86::current_cpu().id.value) && !t->migration_pins) {
#if TUNIX_SCHED_SHARED
            shared_stop(*t, sched::SharedStop::ready);
#elif TUNIX_SCHED_EEVDF
            if (t->fair.state() == sched::FairState::running) {
                QueueGuard queue(s);
                const auto now = fair_time(s);
                fair_check(s.fair.stop(now, sched::FairStop::ready));
                fair_check(s.fair.extract(t->fair, now, t->fair_lag));
            }
#endif
            enqueue(*t);
            return true;
        }
#if TUNIX_SCHED_EEVDF
        if (!t->realtime.priority() && !t->fair.owner()) {
            // Admit stolen work before selecting against local arrivals. Its
            // detached reference survived the affinity revalidation above.
            t->cpu = x86::current_cpu().id;
            t->fair_cpu = t->cpu.value;
            QueueGuard queue(s);
            fair_check(fair_admit(s, *t, fair_time(s)));
            t->fair_lag = 0;
            fair_link(s, *t);
            __atomic_add_fetch(&s.load, 1u, __ATOMIC_RELAXED);
            return true;
        }
#endif
        t->cpu = x86::current_cpu().id;
#if TUNIX_SCHED_WAKE_PROFILE
        interactive::dispatched();
#if TUNIX_KEY_LATENCY_PROFILE
        const auto unsafe_return = interactive::take_unsafe_return();
#endif
        if (t->profile_pending) {
            t->record(TU_IPC_WAKES);
            t->profile_wake = t->profile_pending;
            t->profile_dispatch = clock::now();
#if TUNIX_KEY_LATENCY_PROFILE
            t->profile_unsafe_return = unsafe_return;
            t->profile_dispatch_cpu = t->cpu.value;
#endif
            t->profile_pending = 0;
            interactive::latency(interactive::wake_dispatch, t->profile_dispatch - t->profile_wake);
        }
#endif
#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST
#if TUNIX_SCHED_TOPOLOGY
        __atomic_store_n(&s.running_owner, process::id(*t->process).value, __ATOMIC_RELAXED);
#endif
        s.probed_idle = false;
        s.publish_running_mask(t->migration_pins || t->realtime.priority() ? nullptr
                                                                           : &t->affinity);
#endif
        t->on_cpu = true;
        __atomic_store_n(&t->state, State::running, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&x86::current_cpu().need_resched, false, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s.load, 1u, __ATOMIC_RELAXED);
    s.current = t;
    x86::current_cpu().draining_work = t->deferred_active;
    x86::set_kernel_entry_stack(reinterpret_cast<uintptr_t>(t->allocation.base) +
                                t->allocation.count * 4096);
#if TUNIX_SCHED_SHARED
    shared_preempt();
#elif TUNIX_SCHED_EEVDF
    fair_preempt(true);
#else
    s.set_due(__atomic_load_n(&s.load, __ATOMIC_RELAXED) > 1 ? clock::now() + 5000000 : UINT64_MAX);
    timer::refresh();
#endif
    x86::current_cpu().kernel_shadow_top = uintptr_t(t->shadow.base) + t->shadow.count * 4096 - 8;
    user::prepare_thread_entry(*t);
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    const auto execution_cpu = x86::current_cpu().id.value;
#if TUNIX_PERF_TESTS
    if (t->dispatches && t->last_execution_cpu != execution_cpu) {
        const auto previous = x86::topology::get(t->last_execution_cpu, execution_cpu / 64);
        if (previous.cache_known && !(previous.llc & (1ull << (execution_cpu % 64))))
            ++t->run_stats.cross_llc_migrations;
    }
#endif
    if (t->dispatches && t->last_execution_cpu != execution_cpu)
        ++t->migrations;
    t->last_execution_cpu = execution_cpu;
    ++t->dispatches;
    t->execution_start = clock::now();
#if TUNIX_PERF_TESTS
    const auto wait =
        t->execution_start >= t->ready_since ? t->execution_start - t->ready_since : 0;
    auto& stats = t->run_stats;
    stats.clock_regressions += t->execution_start < t->ready_since;
    if (t->wake_timed) {
        const auto elapsed =
            t->execution_start >= t->wake_since ? t->execution_start - t->wake_since : 0;
        stats.clock_regressions += t->execution_start < t->wake_since;
        stats.last_notification_ns = t->wake_since;
        stats.last_dispatch_ns = t->execution_start;
        stats.wake_ns += elapsed;
        if (elapsed > stats.wake_max_ns)
            stats.wake_max_ns = elapsed;
        ++stats.wake_samples;
        t->wake_timed = false;
    }
    stats.runnable_ns += wait;
    if (wait > stats.runnable_max_ns)
        stats.runnable_max_ns = wait;
    ++stats.runnable_samples;
    unsigned bucket = 0;
    for (auto value = wait; value > 1 && bucket < 31; value >>= 1)
        ++bucket;
    ++stats.runnable_histogram[bucket];
    t->ready_timed = false;
#endif
#endif
#if TUNIX_SCHED_GROUP_LLC
    const auto group_start = clock::now();
#endif
    process::execution_begin(*t->process, x86::current_cpu().id.value, clock::now(), t->cpu_time);
    user::observe_cpu_timer(t->cpu_timer_clock, true);
    x86_switch_context(&s.idle, &t->machine);
    process::execution_end(*t->process, x86::current_cpu().id.value, clock::now());
    if (t->bandwidth.owner)
        user::workload::leave_cpu(*t);
    user::observe_cpu_timer(t->cpu_timer_clock, false);
#if TUNIX_SCHED_GROUP_LLC
    const auto group_now = clock::now();
    process::observe_execution(*t->process, x86::current_cpu().id.value, group_now,
                               group_now - group_start);
#endif
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    const auto elapsed = clock::now() - t->execution_start;
    t->scheduled_ns += elapsed;
#if TUNIX_PERF_TESTS
    t->burst_ns += elapsed;
    if (t->state == State::sleeping || t->state == State::dead) {
        ++t->run_stats.bursts;
        t->run_stats.burst_total_ns += t->burst_ns;
        if (t->burst_ns > t->run_stats.burst_max_ns)
            t->run_stats.burst_max_ns = t->burst_ns;
        t->burst_ns = 0;
    }
#endif
#endif
    user::finish_thread_leave();

    // Execution has switched back onto the CPU's idle stack. Finish accounting
    // and remove the running marker before making the old thread stealable.
    s.set_due(UINT64_MAX);
    timer::refresh();
    s.current = nullptr;
    x86::current_cpu().draining_work = false;
    __atomic_sub_fetch(&s.load, 1u, __ATOMIC_RELAXED);
    x86::set_kernel_entry_stack(s.idle_top);
    x86::current_cpu().kernel_shadow_top =
        uintptr_t(s.idle_shadow.base) + s.idle_shadow.count * 4096 - 8;
    bool dead;
    {
        LockedIrq state(t->lock);
        t->on_cpu = false;
#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST
#if TUNIX_SCHED_TOPOLOGY
        __atomic_store_n(&s.running_owner, 0ull, __ATOMIC_RELAXED);
#endif
        s.publish_running_mask(nullptr);
        auto requested = __atomic_load_n(&s.requested_cpu, __ATOMIC_ACQUIRE);
        if (requested != UINT32_MAX)
            requested = __atomic_exchange_n(&s.requested_cpu, UINT32_MAX, __ATOMIC_ACQ_REL);
#endif
        dead = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == State::dead;
#if TUNIX_SCHED_SHARED
        shared_stop(*t, dead ? sched::SharedStop::retired
                        : (t->state == State::yielding || t->wake_pending)
                            ? sched::SharedStop::ready
                            : sched::SharedStop::blocked);
#elif TUNIX_SCHED_EEVDF
        if (t->realtime.priority()) {
            QueueGuard queue(s);
            const auto now = fair_time(s);
            s.realtime_budget.charge(s.realtime_start, now);
            if (t->realtime.charge(now - s.realtime_start, realtime_quantum_ns)) {
                t->realtime.renew();
                t->realtime_yield = true;
            }
        } else {
            QueueGuard queue(s);
            const auto disposition = dead ? sched::FairStop::retired
                                     : (t->state == State::yielding || t->wake_pending)
                                         ? sched::FairStop::ready
                                         : sched::FairStop::blocked;
            fair_check(s.fair.stop(fair_time(s), disposition));
        }
        if (dead && !t->realtime.priority()) {
            fair_check(t->fair_lease);
            t->fair_lease = false;
            release(*t);
        }
        if (!dead)
            apply_schedule_offstack(*t);
#endif
        if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == State::yielding ||
            (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == State::sleeping && t->wake_pending)) {
            t->wake_pending = false;
#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST
            const auto home = x86::topology::get(t->cpu.value, requested / 64);
            if (!t->realtime.priority() && requested < smp::online_count() &&
                t->state == State::yielding && !t->migration_pins &&
                t->affinity.contains(requested) &&
                (home.llc & ~home.siblings & (1ull << (requested % 64))) &&
                tuning::get(tuning::scheduler_smt) == 2 && clock::now() >= t->balance_after &&
                busy_sibling(t->cpu.value) && empty_core(requested)) {
                // A brief interactive wake on the destination can otherwise
                // pull the same worker back to its sibling on every frame.
                t->balance_after = clock::now() + 10 * balance_interval;
                enqueue(*t, {requested});
            } else
#endif
                enqueue(*t);
        }
    }
    if (dead) {
        // Wake joiners under the execution reference; publish retirement last,
        // after releasing it. No code may access t after that publication.
        void* user_task = t->user_data;
        __atomic_store_n(&t->exited, true, __ATOMIC_RELEASE);
        t->joiners.wake_all();
        release(*t);
        t->charge.retire();
        __atomic_store_n(&t->state, State::retired, __ATOMIC_RELEASE);
        // Reclamation may start immediately after queue publication.
        if (user_task)
            user::retire_task(user_task);
    }
    return true;
}

uint64_t slice_deadline() {
    auto& s = scheduler();
    const auto due = s.due();
    // A lone fair task normally runs tickless. A finite bandwidth grant
    // must expire independently of fair deadlines and competing work.
    return s.current && s.current->bandwidth.expires < due ? s.current->bandwidth.expires : due;
}

void on_timer(uint64_t now) {
    auto& s = scheduler();
    if (s.current && now >= s.current->bandwidth.expires)
        s.current->bandwidth.expires = UINT64_MAX; // Charge on switch or user return.
    if (s.current && now >= s.due()) {
#if TUNIX_PERF_TESTS
        ++s.statistics.slice_expiries;
#endif
        s.set_due(UINT64_MAX);
        preempt::request();
    }
}

#if TUNIX_SCHED_WAKE_PROFILE
void profile_syscall(Thread& t, uint64_t number, uint64_t operation, long result) {
    t.record(TU_IPC_ENTRIES);
    switch (number) {
    case TU_READ:
    case TU_WRITE:
    case TU_READV:
    case TU_WRITEV:
    case TU_SENDTO:
    case TU_SENDMSG:
    case TU_RECVMSG:
    case TU_RECVFROM:
        t.record(TU_IPC_IO);
        if (result > 0)
            t.record(TU_IPC_BYTES, uint64_t(result));
        break;
    case TU_POLL:
    case TU_PPOLL:
    case TU_SELECT:
    case TU_PSELECT:
    case TU_EVENT_WAIT:
    case TU_EVENT_SET_WAIT:
        t.record(TU_IPC_WAITS);
        break;
    case TU_SERVICE_CONTROL:
        if (operation == TU_SERVICE_BINDING)
            t.record(TU_IPC_BINDINGS);
        break;
    }
}

tunix_ipc_stats ipc_statistics(const Thread& t) {
    tunix_ipc_stats stats;
    for (unsigned i = 0; i < TU_IPC_COUNTERS; ++i)
        stats.value[i] = __atomic_load_n(&t.ipc_profile.value[i], __ATOMIC_RELAXED);
    return stats;
}
#endif

bool execution_statistics(tunix_thread_stats& out) {
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    x86::IrqGuard guard;
    auto* t = current();
    if (!t)
        return false;
    out = {1,
           sizeof(out),
           t->scheduled_ns + clock::now() - t->execution_start,
           t->dispatches,
           t->execution_preemptions,
           t->migrations,
           t->parks};
    return true;
#else
    (void)out;
    return false;
#endif
}

bool run_statistics(Thread& t, RunStatistics& out) {
#if TUNIX_PERF_TESTS
    x86::IrqGuard guard;
    const bool running = current() == &t;
    if (!running && !finished(t))
        return false;
    out = t.run_stats;
    out.scheduled_ns = t.scheduled_ns + (running ? clock::now() - t.execution_start : 0);
    out.dispatches = t.dispatches;
    out.preemptions = t.execution_preemptions;
    out.migrations = t.migrations;
    out.parks = t.parks;
    return true;
#else
    (void)t;
    (void)out;
    return false;
#endif
}

bool scheduler_statistics(unsigned cpu, SchedulerStatistics& out) {
#if TUNIX_PERF_TESTS
    return smp::call(
        {cpu},
        [](void* pointer) {
            auto& s = scheduler();
            LockedIrq guard(s.lock);
            auto& out = *static_cast<SchedulerStatistics*>(pointer);
            out = s.statistics;
            out.timer_programs = x86::current_cpu().timer_programs;
            out.timer_reuses = x86::current_cpu().timer_reuses;
            out.timer_interrupts = x86::current_cpu().timer_interrupts;
            out.timer_handler_max_ns = x86::current_cpu().timer_handler_max_ns;
        },
        &out);
#else
    (void)cpu;
    (void)out;
    return false;
#endif
}

uint64_t preemptions() {
    x86::IrqGuard guard;
    return scheduler().preemptions;
}

// The thread floor travels with migration; the CPU floor protects its local
// readers. IF must be clear so neither owner changes during these updates.
uint64_t clamp_time(uint64_t candidate) {
    auto& cpu = x86::current_cpu();
    auto* t = scheduler().current;
    if (t && candidate < t->clock_floor)
        candidate = t->clock_floor;
    candidate = clock::clamp_cpu_floor(cpu.id.value, candidate);
    if (t)
        t->clock_floor = candidate;
    return candidate;
}

// Preempt only a safe, outermost kernel/user return. IST/emergency frames and
// interrupted atomic regions must resume before any scheduling handoff.
void interrupt_return(x86::InterruptFrame& frame) {
    auto& cpu = x86::current_cpu();
    if (frame.vector == 2 || frame.vector == 8 || frame.vector == 18)
        return;
    if (!(frame.rflags & (1ull << 9)) || cpu.interrupt_depth || cpu.preempt_count) {
#if TUNIX_KEY_LATENCY_PROFILE
        if (preempt::pending())
            interactive::unsafe_return();
#endif
        return;
    }
    if (!preempt::pending())
        return;
    auto& s = scheduler();
    if (!s.current)
        return;
    __atomic_store_n(&cpu.need_resched, false, __ATOMIC_RELAXED);
#if TUNIX_SCHED_SHARED
    if (!shared_preempt())
        return;
#elif TUNIX_SCHED_EEVDF
    if (!fair_preempt())
        return;
#endif
    ++s.preemptions;
    auto* t = s.current;
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    ++t->execution_preemptions;
#endif
    {
        LockedIrq guard(t->lock);
        __atomic_store_n(&t->state, State::yielding, __ATOMIC_RELEASE);
    }
    x86_switch_context(&t->machine, &s.idle);
}

#if TUNIX_SELF_TESTS
void diagnose_scheduler() {
#if TUNIX_SCHED_SHARED
    struct Sample {
        uint64_t id, state, cpu, allowed, rate, remaining, debt, lag;
    };

    struct Slot {
        uint64_t cpu, running, selected;
    };

    OwnedArray<Sample> samples;
    OwnedArray<Slot> slots;
    if (!samples.allocate(task_resource::limits().threads) ||
        !slots.allocate(smp::online_count())) {
        KLOG(error, "sched-dump", "unable to allocate scheduler snapshot");
        return;
    }

    for (unsigned leader = 0; leader < smp::online_count(); ++leader) {
        if (shared_index(leader) != leader)
            continue;
        unsigned count = 0, cpus;
        {
            auto& domain = shared_domains[leader];
            SharedGuard guard(domain);
            const auto& policy = domain.policy;
            cpus = policy.cpus();
            const auto words = 1 + (cpus - 1) / 64;
            for (unsigned slot = 0; slot < cpus; ++slot) {
                const auto* running = policy.running(slot);
                const auto* selected = policy.selected(slot);
                slots[slot] = {domain.global(slot), running ? running->identity() : 0,
                               selected ? selected->identity() : 0};
            }
            for (auto* t = policy.first_member(); t; t = t->next_member()) {
                const auto lag = t->lag() / sched::SharedPolicy::scale;
                unsigned allowed = 0;
                for (unsigned word = 0; word < words; ++word)
                    allowed += __builtin_popcountll(t->allowed(word));
                const auto cpu = t->cpu() < cpus ? domain.global(t->cpu()) : UINT32_MAX;
                samples[count++] = {
                    t->identity(), uint64_t(t->state()), cpu,     allowed,
                    t->rate(),     t->remaining(),       lag < 0, uint64_t(lag < 0 ? -lag : lag)};
            }
        }
        for (unsigned i = 0; i < cpus; ++i)
            KLOG(error, "sched-dump", "CPU=%u running=%u selected=%u", slots[i].cpu,
                 slots[i].running, slots[i].selected);
        for (unsigned i = 0; i < count; ++i) {
            const auto& t = samples[i];
            KLOG(error, "sched-dump",
                 "id=%u state=%u cpu=%u allowed-cpus=%u rate=%u remaining=%u debt=%u lag-ns=%u",
                 t.id, t.state, t.cpu, t.allowed, t.rate, t.remaining, t.debt, t.lag);
        }
    }
#endif
}
#endif

bool finished(const Thread& thread) {
    return __atomic_load_n(&thread.state, __ATOMIC_ACQUIRE) == State::retired;
}

// Reclamation requires sole creator ownership, an off-stack retired thread,
// and no timer/deferred references. finished() alone is not sufficient.
bool reap(Thread& t) {
    x86::IrqGuard guard;
    if (x86::current_cpu().interrupt_depth || x86::current_cpu().draining_work ||
        preempt::depth() || !finished(t) || t.sleeper.queued || t.sleeper.running ||
        t.sleeper.work.executing() || t.sleeper.queue != nullptr)
        return false;
    unsigned sole = 1;
    if (!__atomic_compare_exchange_n(&t.references, &sole, 0u, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_RELAXED))
        return false;
#if TUNIX_SCHED_EEVDF
    if (t.priority_sources.count())
        debug::panic("scheduler", "retired thread still owns priority sources");
#endif
    if (!memory::free_pages(t.allocation)) {
        __atomic_store_n(&t.references, 1u, __ATOMIC_RELEASE);
        return false;
    }
    if (!memory::free_shadow_pages(t.shadow))
        debug::panic("cet", "thread shadow retirement failed");
    if (!memory::free_pages(t.extended_state))
        debug::panic("thread", "extended-state reclamation failed");
#if TUNIX_SCHED_WORKLOAD_GROUPS
    if (t.charge.origin() == task_resource::Origin::user)
        drop_lane_credits(sched::WorkloadPath::levels);
#endif
    process::detach(*t.process, t);
    auto charge = static_cast<task_resource::Ticket&&>(t.charge);
    t.~Thread();
    if (!memory::deallocate(&t))
        debug::panic("thread", "object reclamation failed");
    return true;
}

namespace {
unsigned* runnable_hint() {
#if TUNIX_SCHED_SHARED
    return &scheduler().shared_work;
#else
    return &scheduler().load;
#endif
}
}

void handoff(const uint64_t& word, uint64_t expected) {
#if TUNIX_SCHED_EEVDF
    const auto window = handoff_ticks();
    if (!window || smp::online_count() < 2 || !preempt::can_block())
        return;

    auto& history = current()->handoff;
    const auto start = clock::tsc();
    if (!history.begin(start, window))
        return;

    // This is running time, charged as usual. Keep interrupts enabled, stay
    // on the CPU whose capabilities were checked and yield to runnable work
    // between hardware attempts. Neither a store wake nor progress by the
    // remote thread is required for correctness.
    preempt::Guard pin;
    const auto& cpu = x86::current_cpu();
    for (;;) {
        if (__atomic_load_n(&word, __ATOMIC_ACQUIRE) != expected) {
            history.hit();
            return;
        }
        if (__atomic_load_n(&scheduler().load, __ATOMIC_RELAXED) != 1 || preempt::pending() ||
            interruption_pending() || cpu.deferred.pending())
            return;
        const auto elapsed = clock::tsc() - start;
        if (elapsed >= window)
            break;
        if (!x86::monitor_slice(cpu.capabilities, word, expected, start + elapsed,
                                window - elapsed))
            return;
    }
    history.miss();
#else
    (void)word;
    (void)expected;
#endif
}

void initialize_domains() {
#if TUNIX_SCHED_SHARED
    shared_finalize();
#endif
}

[[noreturn]] void idle() {
    x86::enable_interrupts();
    for (;;) {
        irq::drain_deferred(32);
        if (run_one())
            continue;
        x86::disable_interrupts();
        if (__atomic_load_n(runnable_hint(), __ATOMIC_RELAXED) != 0 ||
            x86::current_cpu().deferred.pending()) {
            x86::enable_interrupts();
            continue;
        }
        const auto& caps = x86::current_cpu().capabilities;
        if (TUNIX_MONITOR_IDLE && caps.arat && (caps.mwait || caps.mwaitx)) {
            // Only the shallow hint (0), never deep C-states. ARAT preserves
            // local event delivery. Monitor, then recheck before the atomic
            // STI/wait boundary; remote run-queue publication changes load.
            const auto* wake = runnable_hint();
            if (caps.mwait)
                asm volatile("monitor" : : "a"(wake), "c"(0), "d"(0) : "memory");
            else
                asm volatile("monitorx" : : "a"(wake), "c"(0), "d"(0) : "memory");
            if (__atomic_load_n(wake, __ATOMIC_RELAXED) || x86::current_cpu().deferred.pending()) {
                x86::enable_interrupts();
                continue;
            }
            // IF is enabled by the adjacent STI. ECX=0 needs no optional
            // interrupt-break extension and also works with TCG's MWAIT.
#if TUNIX_SELF_TESTS
            __atomic_add_fetch(&x86::current_cpu().idle_wait_entries, uint64_t(1),
                               __ATOMIC_RELAXED);
#endif
            if (caps.mwait)
                asm volatile("sti; mwait" : : "a"(0), "c"(0) : "memory");
            else
                asm volatile("sti; mwaitx" : : "a"(0), "c"(0), "b"(0) : "memory");
        } else {
#if TUNIX_SELF_TESTS
            __atomic_add_fetch(&x86::current_cpu().idle_wait_entries, uint64_t(1),
                               __ATOMIC_RELAXED);
#endif
            asm volatile("sti; hlt" : : : "memory");
        }
#if TUNIX_SELF_TESTS
        __atomic_add_fetch(&x86::current_cpu().idle_wait_returns, uint64_t(1), __ATOMIC_RELAXED);
#endif
    }
}

CpuMask affinity(const Thread& t) {
    return t.affinity.load(0);
}

x86::CpuId assigned_cpu(Thread& t) {
    LockedIrq guard(t.lock);
    return t.cpu;
}

bool profile_sample(uint64_t& wall, uint64_t& cpu, void**& context) {
    x86::IrqGuard guard;
    auto* t = current();
    account::Times sample;
    wall = clock::now();
    if (!t || !t->cpu_time.read(wall, sample))
        return false;
    cpu = sample.user + sample.kernel;
    context = &t->storage_profile_context;
    return true;
}

user::CpuTimerWatch& cpu_timer_watch(Thread& target) {
    return target.cpu_timer_clock;
}

bool cpu_timer_sample(const Thread& target, uint64_t now, uint64_t& used) {
    account::Times value;
    if (!target.cpu_time.read(now, value))
        return false;
    used = UINT64_MAX - value.user < value.kernel ? UINT64_MAX : value.user + value.kernel;
    return true;
}

bool usage_times(Thread& t, account::Usage& out, bool force_rpc) {
    account::Times sample;
    if (!force_rpc && t.cpu_time.read(clock::now(), sample)) {
        out = {sample.user, sample.kernel};
        return true;
    }
    x86::CpuId cpu;
    {
        LockedIrq guard(t.lock);
        if (!t.on_cpu) {
            // A dispatch must take this lock before becoming a writer.
            if (!t.cpu_time.read(clock::now(), sample))
                debug::panic("account", "inactive thread publication unstable");
            out = {sample.user, sample.kernel};
            return true;
        }
        cpu = t.cpu;
        __atomic_add_fetch(&t.migration_pins, 1u, __ATOMIC_RELAXED);
#if TUNIX_SCHED_SHARED
        shared_affinity(t);
#endif
    }

    struct Request {
        Thread* thread;
        account::Times value;
        bool valid = false;
    } request{&t, {}};

    const bool called = smp::call(
        cpu,
        [](void* pointer) {
            auto& request = *static_cast<Request*>(pointer);
            auto& target = *request.thread;
            LockedIrq guard(target.lock);
            // The pin was acquired on-stack, before any subsequent enqueue/steal.
            // No pending detached migration can predate that ownership point.
            if (target.on_cpu && target.cpu.value != x86::current_cpu().id.value)
                debug::panic("account", "sampled thread migrated while pinned");
            request.valid = target.cpu_time.read(clock::now(), request.value);
        },
        &request);
    {
        LockedIrq guard(t.lock);
        __atomic_sub_fetch(&t.migration_pins, 1u, __ATOMIC_RELAXED);
#if TUNIX_SCHED_SHARED
        shared_affinity(t);
#elif TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST
        QueueGuard queue(scheduler_for(t.fair_cpu));
        if (t.fair_linked)
            update_mobile(scheduler_for(t.fair_cpu), t);
#endif
    }
    if (called && !request.valid)
        debug::panic("account", "pinned thread publication unstable");
    if (called)
        out = {request.value.user, request.value.kernel};
    return called;
}

// Changing affinity requests a handoff; it does not move an executing stack.
// Pinned timed waiters complete cancellation on their previous CPU first.
namespace {
// t.lock held; all scheduler publication follows the same path for explicit
// requests and restoration after a temporary control scope.
void apply_affinity(Thread& t, const x86::CpuBitmap& mask) {
    for (size_t word = 0; word < t.affinity.words(); ++word)
        t.affinity.store(word, mask[word]);
#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST
    if (t.on_cpu && !t.realtime.priority())
        scheduler_for(t.cpu.value).publish_running_mask(t.migration_pins ? nullptr : &t.affinity);
#endif
#if TUNIX_SCHED_SHARED
    shared_affinity(t);
#endif
#if TUNIX_SCHED_EEVDF
    if (t.realtime.priority() && !t.migration_pins && !mask.contains(t.cpu.value)) {
        const auto previous = t.cpu;
        auto& source = scheduler_for(previous.value);
        bool removed;
        {
            QueueGuard queue(source);
            removed = source.realtime.remove(t.realtime);
            if (removed)
                __atomic_sub_fetch(&source.load, 1u, __ATOMIC_RELAXED);
        }
        if (removed) {
            // A queued task can move even if a higher priority task occupies
            // the old CPU. A detached selector revalidates affinity itself.
            enqueue(t);
            kick(previous);
            return;
        }
    }
#endif
#if TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST
    {
        QueueGuard queue(scheduler_for(t.fair_cpu));
        if (t.fair_linked)
            update_mobile(scheduler_for(t.fair_cpu), t);
    }
#endif
    kick(t.cpu);
    // Wake idle CPUs so newly eligible queued work can be stolen.
    for (unsigned i = 0; i < smp::online_count(); ++i)
        if (mask.contains(i))
            kick({i});
}
}

bool inherit_affinity(Thread& child, Thread* creator, const x86::CpuBitmap& ceiling) {
    // The child is private. Its prepaid restore buffer can hold the snapshot
    // across unlocking the creator and taking the child's placement lock.
    auto& snapshot = child.affinity_restore;
    if (creator) {
        LockedIrq guard(creator->lock);
        const auto& source = creator->bsp_scopes ? creator->affinity_restore : creator->affinity;
        for (size_t word = 0; word < snapshot.words(); ++word)
            snapshot.store(word, source[word] & ceiling[word]);
    } else {
        for (size_t word = 0; word < snapshot.words(); ++word)
            snapshot.store(word, ceiling[word]);
    }
    if (!snapshot.any())
        return false;
    LockedIrq guard(child.lock);
    apply_affinity(child, snapshot);
    return true;
}

bool set_affinity(Thread& t, CpuMask mask) {
    return set_affinity(t, x86::CpuBitmap{mask});
}

bool set_affinity(Thread& t, const x86::CpuBitmap& mask) {
    const auto count = smp::online_count();
    for (size_t word = 0; word < mask.words(); ++word) {
        const auto valid = word * 64 < count ? x86::cpu_bits(count - word * 64) : 0;
        if ((mask[word] & ~valid) || (word >= t.affinity.words() && mask[word]))
            return false;
    }
    if (!mask.any())
        return false;
    LockedIrq guard(t.lock);
    if (t.worker || __atomic_load_n(&t.state, __ATOMIC_ACQUIRE) == State::dead ||
        __atomic_load_n(&t.state, __ATOMIC_ACQUIRE) == State::retired ||
        __atomic_load_n(&t.state, __ATOMIC_ACQUIRE) == State::free)
        return false;
    if (t.bsp_scopes) {
        for (size_t word = 0; word < t.affinity_restore.words(); ++word)
            t.affinity_restore.store(word, mask[word]);
    } else
        apply_affinity(t, mask);
    return true;
}

void requested_affinity(Thread& t, x86::CpuBitmap& snapshot) {
    LockedIrq guard(t.lock);
    const auto& source = t.bsp_scopes ? t.affinity_restore : t.affinity;
    for (size_t word = 0; word < snapshot.words(); ++word)
        snapshot.store(word, source[word]);
}

CpuMask requested_affinity(Thread& t) {
    LockedIrq guard(t.lock);
    return t.bsp_scopes ? t.affinity_restore.load(0) : t.affinity.load(0);
}

BspControlScope::BspControlScope() : thread_(current()) {
    if (!thread_ || !preempt::can_block() || thread_->worker)
        debug::panic("irq-control", "invalid BSP control scope");
    {
        LockedIrq guard(thread_->lock);
        if (!thread_->bsp_scopes) {
            for (size_t word = 0; word < thread_->affinity.words(); ++word)
                thread_->affinity_restore.store(word, thread_->affinity.load(word));
            apply_affinity(*thread_, x86::CpuBitmap{1});
        }
        if (thread_->bsp_scopes == UINT32_MAX)
            debug::panic("irq-control", "BSP scope nesting overflow");
        ++thread_->bsp_scopes;
    }
    while (x86::current_cpu().id.value)
        reschedule();
}

BspControlScope::~BspControlScope() {
    LockedIrq guard(thread_->lock);
    if (current() != thread_ || !thread_->bsp_scopes)
        debug::panic("irq-control", "invalid BSP scope release");
    if (!--thread_->bsp_scopes)
        apply_affinity(*thread_, thread_->affinity_restore);
}

bool in_deferred() {
    x86::IrqGuard guard;
    return x86::current_cpu().draining_work;
}

void set_deferred(bool active) {
    if (current())
        current()->deferred_active = active;
    x86::current_cpu().draining_work = active;
}

bool is_worker() {
    return current() && current()->worker;
}

bool worker_started() {
    x86::IrqGuard guard;
    return __atomic_load_n(&scheduler().worker, __ATOMIC_ACQUIRE) != nullptr;
}

void wake_worker() {
    scheduler().work_wait.wake_all();
    if (!worker_started())
        preempt::request(); // Bootstrap drains run on idle.
}

#if TUNIX_WORKER_MIGRATION_TEST
void verify_migratable_worker(const char* role) {
    auto& task = *current();
    const auto cpus = smp::online_count();
    x86::CpuBitmap mask, destination_mask;
    if (!mask.configure(cpus) || !destination_mask.configure(cpus))
        debug::panic("worker-migration", "cannot allocate CPU masks");
    requested_affinity(task, mask);
    for (size_t word = 0; word < mask.words(); ++word)
        if (mask[word] != x86::cpu_bits(cpus - word * 64))
            debug::panic("worker-migration", "ordinary worker has restricted affinity");
    auto move = [&](unsigned cpu) {
        destination_mask.set(cpu);
        if (!set_affinity(task, destination_mask))
            debug::panic("worker-migration", "affinity update failed");
        destination_mask.clear(cpu);
        const auto limit = clock::now() + 2000000000;
        while (x86::current_cpu().id.value != cpu) {
            if (clock::now() >= limit)
                debug::panic("worker-migration", "handoff timed out");
            yield();
        }
    };
    move(0);
    // Leave a real CPU-local timeout behind before moving this production
    // worker's stack. Normal completion/IRQ work then starts on the other CPU.
    if (!sleep_until(clock::now() + 1000000))
        debug::panic("worker-migration", "timer retirement failed");
    const auto destination = smp::online_count() - 1;
    move(destination);
    if (!set_affinity(task, mask))
        debug::panic("worker-migration", "mask restore failed");
    KLOG(info, "worker-migration", "%s timeout and CPU handoff passed CPUs=%u", role,
         uint64_t(smp::online_count()));
}
#endif

// Workers are CPU-affine consumers of that CPU's deferred queue. Before
// publication, early boot drains the queue directly instead.
bool start_workers() {
    for (unsigned i = 0; i < smp::online_count(); ++i) {
        if (__atomic_load_n(&scheduler_for(i).worker, __ATOMIC_ACQUIRE))
            return false;
        auto* t = create(
            [](void*) {
                {
                    x86::IrqGuard guard;
                    current()->worker = true;
                    __atomic_store_n(&scheduler().worker, current(), __ATOMIC_RELEASE);
                }
                for (;;) {
                    scheduler().work_wait.wait(
                        [](void*) { return x86::current_cpu().deferred.pending() != 0; }, nullptr);
                    irq::drain_deferred(32);
                    yield();
                }
            },
            nullptr, {i});
        if (!t)
            return false;
        __atomic_store_n(&scheduler_for(i).worker, t, __ATOMIC_RELEASE);
    }
    return true;
}

#if TUNIX_SELF_TESTS
static bool allocation_self_test() {
    if (!process::allocation_self_test())
        return false;
    const auto baseline = task_resource::statistics();
    auto balanced = [&] {
        const auto now = task_resource::statistics();
        return now.bytes == baseline.bytes && now.threads.count() == baseline.threads.count() &&
               now.processes.count() == baseline.processes.count() && !now.threads.reserved &&
               !now.threads.retiring;
    };
    // The first CPU beyond prepared storage must fail before indexing CPU-local state.
    task_resource::Error invalid_cpu_error;
    const x86::CpuId missing{unsigned(secondary_schedulers.size + 1)};
    if (prepare(
            process::kernel_process(), [](void*) {}, nullptr, missing, false, &invalid_cpu_error) ||
        invalid_cpu_error != task_resource::Error::invalid || !balanced())
        return false;
    for (unsigned step = 1; step <= 5; ++step) {
        task_resource::Error error;
        if (prepare(
                process::kernel_process(), [](void*) {}, nullptr, automatic_cpu, false, &error,
                step) ||
            error != task_resource::Error::memory || !balanced())
            return false;
    }
    // Cross both old storage ceilings without publishing runnable work. H2's
    // bounded policy deliberately retains a smaller admission limit.
    const auto& limits = task_resource::limits();
    const unsigned count = limits.threads >= 256 && limits.bytes >= 32 * 1024 * 1024 ? 160 : 96;
    process::Process* owners[40]{};
    Thread* tasks[160]{};
    bool okay = true;
    for (auto& owner : owners) {
        owner = process::create_kernel("dynamic-owner-test");
        if (!owner) {
            okay = false;
            break;
        }
    }
    if (okay) {
        for (unsigned i = 0; i < count; ++i) {
            tasks[i] = create_suspended(*owners[i % 40], [](void*) {}, nullptr);
            if (!tasks[i]) {
                okay = false;
                break;
            }
        }
    }
    if (okay) {
        retain(*tasks[0]);
        okay = !cancel(*tasks[0]) && !process::destroy(*owners[0]);
        release(*tasks[0]);
        const auto now = task_resource::statistics();
        okay = okay && now.threads.live == baseline.threads.live + count &&
               now.processes.live == baseline.processes.live + 40;
    }
    // Reverse membership removal exercises constant-time unlink on every owner.
    for (unsigned i = count; i; --i)
        if (tasks[i - 1] && !cancel(*tasks[i - 1]))
            okay = false;
    for (auto* owner : owners)
        if (owner && !process::destroy(*owner))
            okay = false;
    if (!balanced())
        okay = false;
    if (okay)
        KLOG(info, "thread", "dynamic objects: %u threads, 40 owners; rollback/accounting passed",
             uint64_t(count));
    return okay;
}
#endif

#if TUNIX_SELF_TESTS && TUNIX_SCHED_EEVDF
static bool realtime_dispatch_self_test(process::Process& owner) {
    struct Fixture {
        WaitQueue wake;
        Thread* parked = nullptr;
        bool release_high = false;
        unsigned step = 0;
        bool rr_peer = false;
        bool okay = true;

        void expect(unsigned number) {
            okay &= ++step == number;
        }
    } fixture;

    auto* high = create_suspended(
        owner,
        [](void* pointer) {
            auto& f = *static_cast<Fixture*>(pointer);
            f.expect(1);
            const auto outcome = f.wake.wait(
                [](void* context) { return static_cast<Fixture*>(context)->release_high; }, &f);
            f.okay &= outcome == WaitResult::ready;
            f.expect(3);
        },
        &fixture);
    auto* first = create_suspended(
        owner,
        [](void* pointer) {
            auto& f = *static_cast<Fixture*>(pointer);
            f.expect(2);
            f.okay &= !set_scheduling(*f.parked, {}) &&
                      !set_scheduling(*f.parked, {Policy::round_robin, 3});
            f.release_high = true;
            f.wake.wake_one();
            preempt::checkpoint();
            f.expect(4); // Higher priority resumes first, then the preempted FIFO owner.
            thread::yield();
            f.expect(6);
        },
        &fixture);
    auto* second = create_suspended(
        owner, [](void* pointer) { static_cast<Fixture*>(pointer)->expect(5); }, &fixture);
    auto* rr = create_suspended(
        owner,
        [](void* pointer) {
            auto& f = *static_cast<Fixture*>(pointer);
            f.expect(7);
            const auto stop = clock::reference_now() + 50000000;
            while (!__atomic_load_n(&f.rr_peer, __ATOMIC_ACQUIRE) && clock::reference_now() < stop)
                x86::pause();
            f.okay &= __atomic_load_n(&f.rr_peer, __ATOMIC_ACQUIRE);
            f.expect(9);
        },
        &fixture);
    auto* rr_peer = create_suspended(
        owner,
        [](void* pointer) {
            auto& f = *static_cast<Fixture*>(pointer);
            f.expect(8);
            __atomic_store_n(&f.rr_peer, true, __ATOMIC_RELEASE);
        },
        &fixture);
    auto* ordinary = create_suspended(
        owner,
        [](void* pointer) {
            auto& f = *static_cast<Fixture*>(pointer);
            f.expect(10);
            auto& task = *current();
            Scheduling schedule;
            f.okay &= !set_scheduling(task, {Policy::fifo, 6}) && task.realtime.priority() == 6;
            f.okay &= !get_scheduling(task, schedule) && schedule.policy == Policy::fifo &&
                      schedule.priority == 6;
            f.okay &=
                !set_scheduling(task, {Policy::other, 5}, SchedulingChange::thread_priority) &&
                task.realtime.priority() == 5;
            f.okay &= !set_scheduling(task, {}) && !task.realtime.priority();
        },
        &fixture);
    if (!high || !first || !second || !rr || !rr_peer || !ordinary)
        return false;
    fixture.parked = high;
    using enum Policy;
    if (set_scheduling(*high, {fifo, 3}) || set_scheduling(*first, {fifo, 2}) ||
        set_scheduling(*second, {fifo, 2}))
        return false;

    Thread* const tasks[]{ordinary, first, second, high, rr, rr_peer};
    for (auto* task : tasks)
        if (!start(*task))
            return false;
    if (set_scheduling(*rr, {round_robin, 1}) || set_scheduling(*rr_peer, {round_robin, 1}))
        return false;
    x86::enable_interrupts();
    while (run_one()) {
    }
    x86::disable_interrupts();
    for (auto* task : tasks)
        if (!finished(*task) || !reap(*task))
            return false;
    if (!fixture.okay || fixture.step != 10) {
        KLOG(error, "scheduler", "realtime dispatch probe failed at step %u",
             uint64_t(fixture.step));
        return false;
    }
    KLOG(info, "scheduler", "realtime dispatch and FIFO/RR ordering passed");
    return true;
}

static bool realtime_bandwidth_self_test(process::Process& owner) {
    struct Fixture {
        unsigned phase = 0; // Release/acquire publications between preempted continuations.
        bool okay = true;

        bool await(unsigned stage) {
            const auto deadline = clock::reference_now() + 1000000000;
            while (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != stage) {
                if (clock::reference_now() >= deadline)
                    return false;
                x86::pause();
            }
            return true;
        }
    } fixture;

    auto* realtime = create_suspended(
        owner,
        [](void* pointer) {
            auto& f = *static_cast<Fixture*>(pointer);
            __atomic_store_n(&f.phase, 1u, __ATOMIC_RELEASE);
            f.okay &= f.await(2);
            __atomic_store_n(&f.phase, 3u, __ATOMIC_RELEASE);
        },
        &fixture);
    auto* ordinary = create_suspended(
        owner,
        [](void* pointer) {
            auto& f = *static_cast<Fixture*>(pointer);
            f.okay &= __atomic_load_n(&f.phase, __ATOMIC_ACQUIRE) == 1;
            __atomic_store_n(&f.phase, 2u, __ATOMIC_RELEASE);
            f.okay &= f.await(3);
        },
        &fixture);
    if (!realtime || !ordinary || set_scheduling(*realtime, {Policy::fifo, 1}) ||
        !start(*ordinary) || !start(*realtime))
        return false;
    x86::enable_interrupts();
    while (run_one()) {
    }
    x86::disable_interrupts();
    if (!reap(*realtime) || !reap(*ordinary) || !fixture.okay)
        return false;
    KLOG(info, "scheduler", "realtime bandwidth exhaustion and replenishment passed");
    return true;
}

static bool priority_sources_self_test(process::Process& process) {
    struct Fixture {
        Thread* owner = nullptr;
        PrioritySource donor, ceiling;
        bool medium_ran = false, okay = true;
        Completion released;
    } fixture;

    auto* boosted = create_suspended(
        process,
        [](void* pointer) {
            auto& f = *static_cast<Fixture*>(pointer);
            auto& task = *current();
            Scheduling base;
            // The effective rank must run ahead of the competing FIFO thread.
            f.okay &= !f.medium_ran && task.realtime.priority() == 20 &&
                      effective_priority(task) == 20 && !get_scheduling(task, base) &&
                      base.policy == Policy::other && !base.priority;
            f.okay &= !set_scheduling(task, {Policy::round_robin, 11}) &&
                      task.realtime.priority() == 20 && !get_scheduling(task, base) &&
                      base.policy == Policy::round_robin && base.priority == 11;
            f.okay &= !update_priority(task, f.donor, 0) && f.medium_ran &&
                      task.realtime.priority() == 12;
            f.okay &= !update_priority(task, f.ceiling, 0) && task.realtime.priority() == 11;
            f.okay &= !set_scheduling(task, {}) && !task.realtime.priority();
            f.released.signal();
        },
        &fixture);
    auto* controller = create_suspended(
        process,
        [](void* pointer) {
            auto& f = *static_cast<Fixture*>(pointer);
            f.okay &= !update_priority(*f.owner, f.donor, 20) &&
                      !update_priority(*f.owner, f.ceiling, 12) &&
                      update_priority(*current(), f.donor, 21) == -TU_EINVAL;
            f.okay &= f.released.wait() == WaitResult::ready;
        },
        &fixture);
    auto* medium = create_suspended(
        process, [](void* pointer) { static_cast<Fixture*>(pointer)->medium_ran = true; },
        &fixture);
    if (!boosted || !controller || !medium)
        return false;
    fixture.owner = boosted;
    if (set_scheduling(*controller, {Policy::fifo, 24}) ||
        set_scheduling(*medium, {Policy::fifo, 15}) || !start(*boosted) || !start(*medium) ||
        !start(*controller))
        return false;

    x86::enable_interrupts();
    while (run_one()) {
    }
    x86::disable_interrupts();
    if (!reap(*boosted) || !reap(*controller) || !reap(*medium) || !fixture.okay)
        return false;

    bool local_change = false;
    auto* alone = create_suspended(
        process,
        [](void* result) {
            auto& task = *current();
            auto& s = scheduler();
            PrioritySource source;
            const auto dispatches = task.dispatches;
            const bool boosted = !update_priority(task, source, 20) &&
                                 task.realtime.priority() == 20 && !s.fair.current();
            const bool restored = !update_priority(task, source, 0) && !task.realtime.priority() &&
                                  s.fair.current() == &task.fair;
            *static_cast<bool*>(result) = boosted && restored && task.dispatches == dispatches;
        },
        &local_change);
    if (!alone || !start(*alone))
        return false;
    x86::enable_interrupts();
    while (run_one()) {
    }
    x86::disable_interrupts();
    if (!reap(*alone) || !local_change)
        return false;
    KLOG(info, "scheduler", "priority sources compose and preserve base policy");
    return true;
}

bool realtime_affinity_self_test() {
    if (smp::online_count() < 2)
        return true;

    struct Fixture {
        bool running = false, release = false;
        unsigned destination = UINT32_MAX;
        bool observed_donation = false;
        unsigned final_priority = 0;
    } fixture;

    auto& owner = process::kernel_process();
    auto* blocker = create_suspended(
        owner,
        [](void* pointer) {
            auto& f = *static_cast<Fixture*>(pointer);
            const auto deadline = clock::reference_now() + 1000000000;
            __atomic_store_n(&f.running, true, __ATOMIC_RELEASE);
            while (!__atomic_load_n(&f.release, __ATOMIC_ACQUIRE) &&
                   clock::reference_now() < deadline) {
                if (current()->realtime.priority() == 9)
                    __atomic_store_n(&f.observed_donation, true, __ATOMIC_RELEASE);
                x86::pause();
            }
            f.final_priority = current()->realtime.priority();
            __atomic_store_n(&f.running, false, __ATOMIC_RELEASE);
        },
        &fixture);
    auto* migrant = create_suspended(
        owner,
        [](void* pointer) {
            auto& f = *static_cast<Fixture*>(pointer);
            if (__atomic_load_n(&f.running, __ATOMIC_ACQUIRE))
                f.destination = x86::current_cpu().id.value;
        },
        &fixture);
    if (!blocker || !migrant || set_scheduling(*blocker, {Policy::fifo, 2}) ||
        set_scheduling(*migrant, {Policy::fifo, 1}) || !set_affinity(*blocker, 2) ||
        !set_affinity(*migrant, 2) || !start(*blocker))
        return false;

    x86::enable_interrupts();
    const auto deadline = clock::reference_now() + 500000000;
    while (!__atomic_load_n(&fixture.running, __ATOMIC_ACQUIRE) &&
           clock::reference_now() < deadline)
        x86::pause();
    const bool relocated = start(*migrant) && set_affinity(*migrant, 1);
    while (!finished(*migrant) && clock::reference_now() < deadline)
        if (!run_one())
            x86::pause();
    PrioritySource donation;
    const auto donated = update_priority(*blocker, donation, 9);
    while (!__atomic_load_n(&fixture.observed_donation, __ATOMIC_ACQUIRE) &&
           clock::reference_now() < deadline)
        x86::pause();
    const auto changed = set_scheduling(*blocker, {Policy::fifo, 3});
    const auto withdrawn = update_priority(*blocker, donation, 0);
    // Wait for the owner to apply the request before asking the worker to exit.
    // A published base priority can precede the off-stack transition.
    while (clock::reference_now() < deadline) {
        // Acquiring the target lock synchronizes with the owner continuation.
        LockedIrq guard(blocker->lock);
        if (!blocker->schedule_pending)
            break;
    }
    __atomic_store_n(&fixture.release, true, __ATOMIC_RELEASE);
    const auto retirement = clock::reference_now() + 500000000;
    while (!finished(*blocker) && clock::reference_now() < retirement)
        x86::pause();
    x86::disable_interrupts();
    if (!relocated || donated || changed || withdrawn || !reap(*blocker) || !reap(*migrant) ||
        !fixture.observed_donation || fixture.destination != 0 || fixture.final_priority != 3)
        return false;
    KLOG(info, "scheduler", "realtime affinity queue handoff passed");
    return true;
}
#endif

bool self_test() {
#if TUNIX_SELF_TESTS
    if (!allocation_self_test() || !user::id_index_self_test() ||
        !user::workload::allocation_self_test())
        return false;
#endif
    irq_probe_ok = true;
    if (!x86::set_interrupt_handler(0xf2, preemption_probe))
        return false;
    auto* process = process::create_kernel("scheduler-test");
    if (!process)
        return false;
#if TUNIX_SELF_TESTS && TUNIX_SCHED_EEVDF
    if (!realtime_dispatch_self_test(*process) || !priority_sources_self_test(*process) ||
        !realtime_bandwidth_self_test(*process))
        return false;
#endif
    const auto pid = process::id(*process);

    struct Probe {
        unsigned steps = 0;
        unsigned ok = 1;
        process::Process* owner;
    } probe{0, true, process};

    auto fn = [](void* p) {
        auto& data = *static_cast<Probe*>(p);
        __atomic_fetch_and(&data.ok, &owner(*current()) == data.owner && id(*current()).value != 0,
                           __ATOMIC_RELAXED);
        asm volatile("int $0xf2" : : : "memory");
        __atomic_fetch_and(&data.ok,
                           irq_probe_ok && !preempt::pending() &&
                               x86::current_cpu().interrupt_depth == 0,
                           __ATOMIC_RELAXED);
        preempt::checkpoint();
        for (unsigned i = 0; i < 8; ++i) {
            __atomic_add_fetch(&data.steps, 1u, __ATOMIC_RELAXED);
            preempt::disable();
            preempt::disable();
            preempt::request();
            __atomic_fetch_and(&data.ok,
                               preempt::depth() == 2 && !preempt::can_block() && !sleep_until(0),
                               __ATOMIC_RELAXED);
            preempt::enable();
            __atomic_fetch_and(&data.ok, preempt::depth() == 1 && preempt::pending(),
                               __ATOMIC_RELAXED);
            preempt::enable(); // Must yield, even without an explicit yield().
            __atomic_fetch_and(&data.ok, preempt::depth() == 0 && !preempt::pending(),
                               __ATOMIC_RELAXED);
        }
        SpinLock lock;
        lock.lock();
        preempt::request();
        __atomic_fetch_and(&data.ok,
                           preempt::depth() == 1 && !preempt::can_block() &&
                               !smp::call(
                                   {0}, [](void*) {}, nullptr) &&
                               !sleep_until(0),
                           __ATOMIC_RELAXED);
        lock.unlock();
        __atomic_fetch_and(&data.ok, preempt::depth() == 0 && !preempt::pending(),
                           __ATOMIC_RELAXED);
        {
            x86::IrqGuard outer;
            {
                x86::IrqGuard inner;
                preempt::request();
            }
            __atomic_fetch_and(&data.ok,
                               preempt::pending() && !preempt::can_block() && !sleep_until(0),
                               __ATOMIC_RELAXED);
        }
        __atomic_fetch_and(&data.ok, !preempt::pending(), __ATOMIC_RELAXED);
        // A real timer expiration must stay pending while preemption is pinned.
        preempt::disable();
        const auto before = preemptions();
        const bool armed = slice_deadline() != UINT64_MAX;
        const auto hold_until = clock::reference_now() + 8000000;
        while (clock::reference_now() < hold_until)
            x86::pause();
        __atomic_fetch_and(&data.ok, (!armed || preempt::pending()) && preemptions() == before,
                           __ATOMIC_RELAXED);
        preempt::enable();
        __atomic_fetch_and(&data.ok, !preempt::pending(), __ATOMIC_RELAXED);
        const auto deadline = clock::now() + 2000000;
        const auto slept = sleep_until(deadline);
        const auto woke = clock::now();
        __atomic_fetch_and(&data.ok, slept && woke >= deadline, __ATOMIC_RELAXED);
    };
    auto* a = create(*process, fn, &probe);
    auto* b = create(*process, fn, &probe);
    if (!a || !b) {
        KLOG(error, "thread", "test allocation failed");
        return false;
    }
    if (process::thread_count(*process) != 2 || process::destroy(*process) ||
        &process::address_space(*process) != &process::address_space(process::kernel_process()) ||
        id(*a).value == id(*b).value)
        return false;
    retain(*a);
    process::retain(*process);
    x86::enable_interrupts();
    const auto limit = clock::now() + 200000000;
    while ((!finished(*a) || !finished(*b)) && clock::now() < limit) {
        irq::drain_deferred(32);
        if (!run_one()) {
            x86::disable_interrupts();
            if (__atomic_load_n(runnable_hint(), __ATOMIC_RELAXED) == 0 &&
                !x86::current_cpu().deferred.pending())
                asm volatile("sti; hlt" : : : "memory");
            else
                x86::enable_interrupts();
        }
    }
    x86::disable_interrupts();
    KLOG(debug, "thread", "self-test steps=%u success=%u", uint64_t(probe.steps),
         uint64_t(probe.ok));
    const auto held = task_resource::statistics();
    if (!probe.ok || probe.steps != 16 || !finished(*a) || !finished(*b) || reap(*a) ||
        held.threads.retiring != 2 || task_resource::statistics().bytes != held.bytes)
        return false;
    release(*a);
    if (!reap(*a) || !reap(*b) || task_resource::statistics().threads.retiring ||
        process::thread_count(*process) || process::destroy(*process))
        return false;
    process::release(*process);
    if (!process::destroy(*process))
        return false;
    auto* reused = process::create_kernel("reused-slot");
    x86::set_interrupt_handler(0xf2, nullptr);
    return reused && process::id(*reused).value > pid.value && process::destroy(*reused);
}
}

extern "C" void x86_interrupt_return(kernel::x86::InterruptFrame& frame) {
    kernel::thread::interrupt_return(frame);
    if (frame.cs == kernel::x86::user_code_selector)
        kernel::user::return_to_user(frame);
}

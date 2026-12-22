// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pager.hpp>
#include <kernel/resident_page.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/heap.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/wait.hpp>
#include <kernel/debug.hpp>
#include <kernel/clock.hpp>
#include <kernel/tuning.hpp>
#include <kernel/file_cache.hpp>
#include <kernel/metadata_cache.hpp>
#include <kernel/scratch.hpp>
#include <kernel/smp.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/preempt.hpp>

namespace kernel::vm::pager {
namespace {
thread::Mutex setup;
OwnedArray<compressed::DecodeScratch> decode_scratch;
bool ready = false;
uint64_t restores = 0, waits = 0, failures = 0, pageouts = 0;
thread::Mutex reclaim_gate;
compressed::Scratch* reclaim_scratch = nullptr;
user::owned::Scan scan;
SpinLock scan_lock;
OwnedArray<compressed::Scratch> worker_scratch;
OwnedArray<uint64_t> reserves;
unsigned reserve_pages = 0;
SpinLock reserve_lock;
uint64_t scans = 0, direct_attempts = 0, direct_progress = 0, worker_ns = 0;
bool started = false, pool_paused = false;
thread::WaitQueue pressure_event, pressure_complete, helper_event;
bool pressure_requested = false;
unsigned active_workers = 1;
uint64_t pressure_epoch = 0;
uint64_t pageout_ns = 0, restore_ns = 0, restore_max_ns = 0, worker_cpu_ns = 0;

bool admission() {
    const auto cap = compressed::limit();
    const auto used = compressed::stats().charged_bytes;
    // Hysteresis also handles shrinking below current use. A sole compressed
    // copy is never evicted to satisfy this administrative ceiling.
    if (!cap || used >= cap - cap / 20)
        __atomic_store_n(&pool_paused, true, __ATOMIC_RELAXED);
    else if (used < cap - cap / 5)
        __atomic_store_n(&pool_paused, false, __ATOMIC_RELAXED);
    return cap && !__atomic_load_n(&pool_paused, __ATOMIC_RELAXED);
}

unsigned sweep(compressed::Scratch& workspace, unsigned maximum, bool age, bool force) {
    const auto deadline = clock::now() + tuning::get(tuning::compression_budget_us) * 1000;
    unsigned done = 0;
    for (unsigned work = 0; work < maximum; ++work) {
        user::owned::Ref page;
        {
            LockedIrq lock(scan_lock);
            if (scan.bucket == 64)
                scan = {};
            page = user::owned::next(scan);
        }
        __atomic_add_fetch(&scans, uint64_t(1), __ATOMIC_RELAXED);
        if (page && (force || user::owned::cold(*page, clock::now(), 0)) &&
            (force || !age || !user::owned::protected_from_reclaim(*page)) &&
            !user::compress_owned_page(*page, workspace, age))
            ++done;
        if (clock::now() >= deadline)
            break;
    }
    return done;
}

// Walk only this application's resident set. Its list lock protects the
// cursor, never alias withdrawal, TLB shootdown or compression.
unsigned local_sweep(user::workload::Controller* owner, user::workload::Controller* target,
                     compressed::Scratch& scratch, bool age, size_t bytes = 0) {
    auto* set = user::workload::resident_set(target);
    if (!set || !tuning::get(tuning::compression_enabled) || !admission())
        return 0;
    const auto deadline = clock::now() + tuning::get(tuning::compression_budget_us) * 1000;
    unsigned progress = 0;
    auto visits = tuning::get(tuning::compression_scan_pages);
    {
        LockedIrq guard(set->lock);
        if (visits > set->anonymous_count)
            visits = set->anonymous_count;
    }
    for (; visits; --visits) {
        if (age ? !user::workload::above_high(owner) : user::workload::has_room(owner, bytes))
            break;
        auto page = user::owned::next(*set);
        if (!page)
            break;
        if (user::owned::cold(*page, clock::now(), 0) &&
            !user::compress_owned_page(*page, scratch, age))
            ++progress;
        if (clock::now() >= deadline)
            break;
    }
    return progress;
}

uint64_t take_reserve() {
    LockedIrq lock(reserve_lock);
    const auto count = __atomic_load_n(&reserve_pages, __ATOMIC_RELAXED);
    if (!count)
        return 0;
    __atomic_store_n(&reserve_pages, count - 1, __ATOMIC_RELAXED);
    return reserves[count - 1];
}

void replenish() {
    while (__atomic_load_n(&reserve_pages, __ATOMIC_RELAXED) < reserves.size &&
           memory::pages.free_pages() > tuning::get(tuning::cache_free_pages) + reserves.size) {
        auto physical = memory::pages.allocate();
        if (!physical)
            break;
        bool consumed = false;
        {
            LockedIrq lock(reserve_lock);
            const auto count = __atomic_load_n(&reserve_pages, __ATOMIC_RELAXED);
            if (count < reserves.size) {
                reserves[count] = physical;
                __atomic_store_n(&reserve_pages, count + 1, __ATOMIC_RELAXED);
                consumed = true;
            }
        }
        if (!consumed)
            memory::pages.release(physical);
    }
}

bool helper_needed(void* context) {
    const auto index = reinterpret_cast<uintptr_t>(context);
    return index < __atomic_load_n(&active_workers, __ATOMIC_ACQUIRE);
}

void worker(void* context) {
    const auto index = unsigned(reinterpret_cast<uintptr_t>(context));
    thread::verify_migratable_worker("VM pressure");
    bool pressure = false;
    uint64_t compact_after = 0;
    for (;;) {
        if (index)
            helper_event.wait(helper_needed, context);
        const bool urgent =
            !index && __atomic_exchange_n(&pressure_requested, false, __ATOMIC_ACQUIRE);
        const auto floor = tuning::get(tuning::cache_free_pages);
        const auto free_pages = memory::pages.free_pages();
        pressure = free_pages < (pressure ? floor + floor / 2 : floor);
        if (!index) {
            // Wake other encoders before doing clean-cache work, which may
            // sleep. Helpers cannot consume a coordinator wake.
            const auto concurrency =
                unsigned(free_pages < floor / 2 && tuning::get(tuning::compression_enabled)
                             ? tuning::get(tuning::compression_workers)
                             : 1);
            const auto previous =
                __atomic_exchange_n(&active_workers, concurrency, __ATOMIC_RELEASE);
            if (concurrency > previous)
                helper_event.wake_all();
            // Restore the emergency reserve immediately. Above that floor
            // let the pager age the file cache without repeatedly unmapping
            // every hot transfer buffer during the hysteresis interval.
            if (urgent || free_pages < floor ||
                memory::scratch_metric(2) > tuning::get(tuning::scratch_pages))
                (void)memory::trim_scratch();
            if (pressure || urgent) {
                const auto deficit = free_pages < floor ? floor - free_pages : 0;
                const auto batch = deficit > 1024 ? 1024 : deficit < 128 ? 128 : deficit;
                (void)cache::reclaim(batch, !urgent);
                vfs::reclaim_metadata();
            }
            if (urgent) {
                __atomic_add_fetch(&pressure_epoch, uint64_t(1), __ATOMIC_RELEASE);
                pressure_complete.wake_all();
            }
            replenish();
            // Give each queued account at most one turn per pass. Requeued
            // entries go to the tail, so the next pass resumes at the first
            // account we could not visit within this worker's time budget.
            const auto budget_end =
                clock::now() + tuning::get(tuning::compression_budget_us) * 1000;
            for (auto turns = user::workload::pending_pressure(); turns; --turns) {
                auto* owner = user::workload::next_pressure();
                if (!owner)
                    break;
                const auto now = clock::now();
                if (user::workload::pressure_due(owner, now)) {
                    if (user::workload::above_high(owner)) {
                        auto* target = user::workload::reclaim_target(owner);
                        const auto files =
                            cache::reclaim(tuning::get(tuning::io_completion_pages), true, target);
                        const auto pages = local_sweep(owner, target, worker_scratch[0], true);
                        // Back off at a full rotation, not after each idle job.
                        user::workload::revisit(owner, now, files || pages || owner != target);
                        user::workload::release_controller(target);
                    }
                } else {
                    user::workload::request_pressure(owner);
                }
                user::workload::release_controller(owner);
                if (clock::now() >= budget_end)
                    break;
            }
            user::workload::drain_retired();
            if (!urgent && !pressure)
                user::promote_background();
        }
        if (pressure && (!index || helper_needed(context)) &&
            tuning::get(tuning::compression_enabled)) {
            const auto begin = clock::now();
            uint64_t wall, cpu_begin = 0, cpu_end = 0;
            void** context;
            const bool sampled = thread::profile_sample(wall, cpu_begin, context);
            if (admission())
                (void)sweep(worker_scratch[index],
                            unsigned(tuning::get(tuning::compression_scan_pages)), true, false);
            else if (!index && begin >= compact_after) {
                (void)compressed::compact(32);
                compact_after = begin + 1000000000;
            }
            __atomic_add_fetch(&worker_ns, clock::now() - begin, __ATOMIC_RELAXED);
            if (sampled && thread::profile_sample(wall, cpu_end, context) && cpu_end >= cpu_begin)
                __atomic_add_fetch(&worker_cpu_ns, cpu_end - cpu_begin, __ATOMIC_RELAXED);
        }
        if (!index) {
            pressure_event.wait(
                [](void*) { return __atomic_load_n(&pressure_requested, __ATOMIC_ACQUIRE); },
                nullptr, clock::now() + 10000000);
        } else if (helper_needed(context)) {
            thread::sleep_until(clock::now() + 10000000);
        }
    }
}
#if TUNIX_SELF_TESTS
void (*restore_hook)(void*) = nullptr;
void* hook_context = nullptr;
size_t allocation_budget = SIZE_MAX;
#endif

}

bool initialize() {
    if (__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
        return true;
    if (!setup.lock())
        return false;
    if (!ready) {
        const auto cpus = smp::online_count();
        if (!decode_scratch.allocate(cpus) || !reserves.allocate(cpus)) {
            decode_scratch.reset();
            setup.unlock();
            return false;
        }
        for (unsigned attempt = 0; attempt < cpus; ++attempt) {
            if (const auto physical = memory::pages.allocate()) {
                // Allocation can fail transiently while another CPU frees RAM.
                // Keep a dense prefix; count-based pop must never encounter holes.
                const auto count = __atomic_load_n(&reserve_pages, __ATOMIC_RELAXED);
                reserves[count] = physical;
                __atomic_store_n(&reserve_pages, count + 1, __ATOMIC_RELAXED);
            }
        }
        __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    }
    setup.unlock();
    return true;
}

bool restore(user::owned::Page& page) {
    const auto begin = clock::now();
    using namespace user;
    for (;;) {
        if (owned::state(page) == owned::State::resident)
            return true;
        auto* handle = owned::begin_restore(page);
        if (!handle) {
            __atomic_add_fetch(&waits, uint64_t(1), __ATOMIC_RELAXED);
            owned::wait(page);
            continue;
        }
#if TUNIX_SELF_TESTS
        if (auto hook = __atomic_exchange_n(&restore_hook, nullptr, __ATOMIC_ACQ_REL))
            hook(hook_context);
#endif
        if (!initialize()) {
            owned::abandon_restore(page);
            compressed::release(handle);
            return false;
        }
        // Refill the same charge, even when a different process is the
        // first reader after compression. Refusal keeps the original token.
        auto* owner = owned::owner(page);
        if (!workload::has_room(owner, 4096 - compressed::footprint(*handle)))
            recover_workload(owner, 4096 - compressed::footprint(*handle));
        bool admitted = owned::fund_restore(page);
#if TUNIX_SELF_TESTS
        auto budget = __atomic_load_n(&allocation_budget, __ATOMIC_RELAXED);
        while (budget != SIZE_MAX) {
            if (!budget) {
                admitted = false;
                break;
            }
            if (__atomic_compare_exchange_n(&allocation_budget, &budget, budget - 1, false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                break;
        }
#endif
        if (admitted)
            prepare_allocation();
        auto physical = admitted ? memory::allocate_frame() : 0;
        if (admitted && !physical)
            physical = take_reserve();
        if (admitted && !physical && recover())
            physical = memory::allocate_frame();
        // The private frame pins the direct-map address. Resolve that mapping
        // in normal process context before borrowing CPU-local scratch.
        auto* output = physical ? memory::physical_pointer({physical}) : nullptr;
        bool okay = false;
        if (output) {
            // Only the bounded snapshot and decode disable preemption.
            preempt::Guard guard;
            auto& workspace = decode_scratch[x86::current_cpu().id.value];
            okay = compressed::restore(*handle, workspace, output);
        }
        if (okay) {
            owned::finish_restore(page, physical);
            __atomic_add_fetch(&restores, uint64_t(1), __ATOMIC_RELAXED);
        } else {
            if (physical && !memory::pages.release(physical))
                debug::panic("pager", "failed restore frame retirement");
            owned::abandon_restore(page);
            __atomic_add_fetch(&failures, uint64_t(1), __ATOMIC_RELAXED);
        }
        compressed::release(handle);
        const auto elapsed = clock::now() - begin;
        __atomic_add_fetch(&restore_ns, elapsed, __ATOMIC_RELAXED);
        auto maximum = __atomic_load_n(&restore_max_ns, __ATOMIC_RELAXED);
        while (maximum < elapsed &&
               !__atomic_compare_exchange_n(&restore_max_ns, &maximum, elapsed, false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
        return okay;
    }
}

Stats stats() {
    return {__atomic_load_n(&restores, __ATOMIC_RELAXED),
            __atomic_load_n(&waits, __ATOMIC_RELAXED),
            __atomic_load_n(&failures, __ATOMIC_RELAXED),
            __atomic_load_n(&pageouts, __ATOMIC_RELAXED),
            __atomic_load_n(&scans, __ATOMIC_RELAXED),
            __atomic_load_n(&direct_attempts, __ATOMIC_RELAXED),
            __atomic_load_n(&direct_progress, __ATOMIC_RELAXED),
            __atomic_load_n(&worker_ns, __ATOMIC_RELAXED),
            __atomic_load_n(&reserve_pages, __ATOMIC_RELAXED),
            __atomic_load_n(&pageout_ns, __ATOMIC_RELAXED),
            __atomic_load_n(&restore_ns, __ATOMIC_RELAXED),
            __atomic_load_n(&restore_max_ns, __ATOMIC_RELAXED),
            __atomic_load_n(&worker_cpu_ns, __ATOMIC_RELAXED)};
}

void record_pageout(uint64_t elapsed) {
    __atomic_add_fetch(&pageout_ns, elapsed, __ATOMIC_RELAXED);
    __atomic_add_fetch(&pageouts, uint64_t(1), __ATOMIC_RELAXED);
}

unsigned reclaim(unsigned maximum, bool age) {
    if (!maximum || !compressed::limit() || !initialize() || !reclaim_gate.lock())
        return 0;
    if (!reclaim_scratch)
        reclaim_scratch = static_cast<compressed::Scratch*>(
            memory::allocate(sizeof(compressed::Scratch), alignof(compressed::Scratch)));
    unsigned reclaimed = 0;
    if (reclaim_scratch) {
        // Root diagnostics deliberately bypass aging/backoff, while retaining
        // the same bounded transactional alias and resident-pin protocol.
        reclaimed = sweep(*reclaim_scratch, maximum, age, true);
    }
    reclaim_gate.unlock();
    return reclaimed;
}

void recover_workload(user::workload::Controller* owner, size_t bytes) {
    auto* scope = user::workload::pressure_scope(owner, bytes);
    if (!scope || !__atomic_load_n(&started, __ATOMIC_ACQUIRE))
        return;
    user::workload::request_pressure(scope);
    if (!reclaim_gate.try_lock())
        return;
    if (!reclaim_scratch)
        reclaim_scratch = static_cast<compressed::Scratch*>(
            memory::allocate(sizeof(compressed::Scratch), alignof(compressed::Scratch)));
    if (reclaim_scratch) {
        // Try the faulting job first. If the aggregate is full, a sibling
        // may own the reclaimable pages. Bound that search to one turn.
        local_sweep(scope, owner, *reclaim_scratch, false, bytes);
        if (!user::workload::has_room(scope, bytes)) {
            auto* target = user::workload::reclaim_target(scope);
            if (target != owner)
                local_sweep(scope, target, *reclaim_scratch, false, bytes);
            user::workload::release_controller(target);
        }
    }
    reclaim_gate.unlock();
}

void prepare_allocation() {
    if (__atomic_load_n(&started, __ATOMIC_ACQUIRE) && memory::pages.free_pages() < 256)
        (void)recover();
}

bool recover() {
    if (!__atomic_load_n(&started, __ATOMIC_ACQUIRE))
        return false;
    // A fault may arrive from a filesystem caller. Delegate file PTE and
    // alias retirement to the page daemon, with a bounded wait for progress.
    if (tuning::get(tuning::cache_frames)) {
        const auto free_before = memory::pages.free_pages();
        auto epoch = __atomic_load_n(&pressure_epoch, __ATOMIC_ACQUIRE);
        __atomic_store_n(&pressure_requested, true, __ATOMIC_RELEASE);
        pressure_event.wake_one();
        pressure_complete.wait(
            [](void* p) {
                return __atomic_load_n(&pressure_epoch, __ATOMIC_ACQUIRE) !=
                       *static_cast<uint64_t*>(p);
            },
            &epoch, clock::now() + 2000000);
        if (memory::pages.free_pages() > free_before)
            return true;
    }
    if (!tuning::get(tuning::compression_enabled) || !admission())
        return false;
    // Like Linux throttle_direct_reclaim(), slow allocating threads when
    // reserves are threatened. A failed try_lock means another fault is
    // already reclaiming. Let it restore headroom before consuming the last
    // frame. A bounded wait also prevents a stalled alias from blocking all
    // other faults indefinitely. Only outer, sleepable faults enter here.
    const auto before = memory::pages.free_pages();
    if (!reclaim_gate.try_lock()) {
        // Allow one sweep budget for scanning and one for handoff.
        const auto sweep_ns = tuning::get(tuning::compression_budget_us) * 1000;
        const auto deadline = clock::now() + 2 * sweep_ns;
        if (!reclaim_gate.lock(deadline))
            return memory::pages.free_pages() > before;
        const bool relieved = memory::pages.free_pages() > before;
        if (relieved || !admission()) {
            reclaim_gate.unlock();
            return relieved;
        }
    }
    __atomic_add_fetch(&direct_attempts, uint64_t(1), __ATOMIC_RELAXED);
    for (unsigned retry = 0; retry < 8; ++retry) {
        (void)sweep(*reclaim_scratch, 128, false, false);
        if (memory::pages.free_pages() > before)
            break;
    }
    const bool progress = memory::pages.free_pages() > before;
    if (progress)
        __atomic_add_fetch(&direct_progress, uint64_t(1), __ATOMIC_RELAXED);
    reclaim_gate.unlock();
    return progress;
}

bool start() {
    if (started || !initialize())
        return false;
    if (!reclaim_scratch)
        reclaim_scratch = static_cast<compressed::Scratch*>(
            memory::allocate(sizeof(compressed::Scratch), alignof(compressed::Scratch)));
    if (!reclaim_scratch)
        return false;
    const auto cpus = smp::online_count();
    if (!worker_scratch.allocate(cpus))
        return false;
    tuning::memory_defaults(memory::pages.managed_pages() * 1024, cpus);
    for (unsigned i = 0; i < cpus; ++i) {
        auto* task = thread::create(worker, reinterpret_cast<void*>(uintptr_t(i)));
        if (!task)
            return false; // Boot caller stops before publishing user tasks.
        thread::release(*task);
    }
    __atomic_store_n(&started, true, __ATOMIC_RELEASE);
    return true;
}

#if TUNIX_SELF_TESTS
void test_restore_hook(void (*hook)(void*), void* context) {
    hook_context = context;
    __atomic_store_n(&restore_hook, hook, __ATOMIC_RELEASE);
}

void test_allocations(size_t budget) {
    __atomic_store_n(&allocation_budget, budget, __ATOMIC_RELAXED);
}
#endif

}

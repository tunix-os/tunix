#include <kernel/pager.hpp>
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

namespace kernel::vm::pager {
namespace {
constexpr unsigned slots = 8;
thread::Mutex setup;
SpinLock workspace_lock;
thread::WaitQueue available;
compressed::Scratch* scratch[slots]{};
unsigned free = 0;
bool ready = false;
uint64_t restores = 0, waits = 0, failures = 0, pageouts = 0;
thread::Mutex reclaim_gate;
compressed::Scratch* reclaim_scratch = nullptr;
user::owned::Scan scan;
SpinLock scan_lock;
constexpr unsigned maximum_workers = 4, reserve_count = 4;
compressed::Scratch* worker_scratch[maximum_workers]{};
uint64_t reserves[reserve_count]{};
unsigned reserve_pages = 0;
SpinLock reserve_lock;
uint64_t scans = 0, direct_attempts = 0, direct_progress = 0, worker_ns = 0;
bool started = false, pool_paused = false;
thread::WaitQueue pressure_event, pressure_complete;
bool pressure_requested = false;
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
            !user::compress_owned_page(*page, workspace, age))
            ++done;
        if (clock::now() >= deadline)
            break;
    }
    return done;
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
    while (__atomic_load_n(&reserve_pages, __ATOMIC_RELAXED) < reserve_count &&
           memory::pages.free_pages() > tuning::get(tuning::cache_free_pages) + reserve_count) {
        auto physical = memory::pages.allocate();
        if (!physical)
            break;
        bool consumed = false;
        {
            LockedIrq lock(reserve_lock);
            const auto count = __atomic_load_n(&reserve_pages, __ATOMIC_RELAXED);
            if (count < reserve_count) {
                reserves[count] = physical;
                __atomic_store_n(&reserve_pages, count + 1, __ATOMIC_RELAXED);
                consumed = true;
            }
        }
        if (!consumed)
            memory::pages.release(physical);
    }
}

void worker(void* context) {
    const auto index = unsigned(reinterpret_cast<uintptr_t>(context));
    thread::verify_migratable_worker("VM pressure");
    bool pressure = false;
    uint64_t compact_after = 0;
    for (;;) {
        const bool urgent =
            !index && __atomic_exchange_n(&pressure_requested, false, __ATOMIC_ACQUIRE);
        const auto floor = tuning::get(tuning::cache_free_pages);
        const auto free_pages = memory::pages.free_pages();
        pressure = free_pages < (pressure ? floor + floor / 2 : floor);
        if (!index) {
            if (pressure || memory::scratch_metric(2) > tuning::get(tuning::scratch_pages))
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
        }
        const auto concurrency =
            free_pages < floor / 2 ? tuning::get(tuning::compression_workers) : 1;
        if (pressure && index < concurrency && tuning::get(tuning::compression_enabled)) {
            const auto begin = clock::now();
            uint64_t wall, cpu_begin = 0, cpu_end = 0;
            void** context;
            const bool sampled = thread::profile_sample(wall, cpu_begin, context);
            if (admission())
                (void)sweep(*worker_scratch[index],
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
        } else
            thread::sleep_until(clock::now() + (index < tuning::get(tuning::compression_workers)
                                                    ? 10000000
                                                    : 250000000));
    }
}
#if TUNIX_SELF_TESTS
void (*restore_hook)(void*) = nullptr;
void* hook_context = nullptr;
size_t allocation_budget = SIZE_MAX;
#endif

unsigned acquire() {
    for (;;) {
        {
            LockedIrq lock(workspace_lock);
            if (free) {
                const auto index = unsigned(__builtin_ctz(free));
                __atomic_store_n(&free, free & ~(1u << index), __ATOMIC_RELEASE);
                return index;
            }
        }
        available.wait([](void*) { return __atomic_load_n(&free, __ATOMIC_ACQUIRE) != 0; },
                       nullptr);
    }
}

void release(unsigned index) {
    {
        LockedIrq lock(workspace_lock);
        if (free & (1u << index))
            debug::panic("pager", "double workspace release");
        __atomic_store_n(&free, free | (1u << index), __ATOMIC_RELEASE);
    }
    available.wake_one();
}
}

bool initialize() {
    if (__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
        return true;
    if (!setup.lock())
        return false;
    if (!ready) {
        for (auto*& workspace : scratch) {
            workspace = static_cast<compressed::Scratch*>(
                memory::allocate(sizeof(compressed::Scratch), alignof(compressed::Scratch)));
            if (!workspace) {
                for (auto*& allocated : scratch) {
                    memory::deallocate(allocated);
                    allocated = nullptr;
                }
                setup.unlock();
                return false;
            }
        }
        for (unsigned attempt = 0; attempt < reserve_count; ++attempt) {
            if (const auto physical = memory::pages.allocate()) {
                // Allocation can fail transiently while another CPU frees RAM.
                // Keep a dense prefix; count-based pop must never encounter holes.
                const auto count = __atomic_load_n(&reserve_pages, __ATOMIC_RELAXED);
                reserves[count] = physical;
                __atomic_store_n(&reserve_pages, count + 1, __ATOMIC_RELAXED);
            }
        }
        __atomic_store_n(&free, (1u << slots) - 1, __ATOMIC_RELEASE);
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
        const auto index = acquire();
        bool admitted = true;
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
        const bool okay = physical && compressed::restore(*handle, *scratch[index],
                                                          memory::physical_pointer({physical}));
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
        release(index);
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
    if (!tuning::get(tuning::compression_enabled) || !admission() || !reclaim_gate.try_lock())
        return false;
    __atomic_add_fetch(&direct_attempts, uint64_t(1), __ATOMIC_RELAXED);
    const auto before = memory::pages.free_pages();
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
    for (auto*& workspace : worker_scratch) {
        workspace = static_cast<compressed::Scratch*>(
            memory::allocate(sizeof(compressed::Scratch), alignof(compressed::Scratch)));
        if (!workspace)
            return false;
    }
    const auto workers = smp::online_count() >= 8 ? 4u : 1u;
    tuning::compression_defaults(memory::pages.managed_pages() * 1024, workers);
    for (unsigned i = 0; i < maximum_workers; ++i) {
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

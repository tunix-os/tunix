// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu_bitmap.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/heap.hpp>
#include <kernel/scratch.hpp>
#include <kernel/buffered_io.hpp>
#include <kernel/tuning.hpp>
#include <kernel/thread.hpp>
#include <kernel/wait.hpp>
#include <kernel/smp.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/memory_lock.hpp>
#if TUNIX_SELF_TESTS
namespace kernel::memory {
namespace {
void require(bool ok, unsigned line = __builtin_LINE()) {
    if (!ok) {
        KLOG(error, "mm-test", "scaling invariant failed line=%u", uint64_t(line));
        debug::panic("mm-test", "scaling invariant failed");
    }
}

struct Shared {
    thread::Completion start;
    unsigned ready[8]{};

    struct Cpu {
        void* object = nullptr;
        void* remote[16]{};
    };

    OwnedArray<Cpu> cpus;
    unsigned heap_ready[3]{}, heap_done[3]{};
};

// All participating threads have singleton affinity. A bounded spin
// barrier synchronizes independent VM/shootdown work without holding locks.
void barrier(unsigned& counter) {
    __atomic_add_fetch(&counter, 1u, __ATOMIC_RELEASE);
    const auto limit = clock::now() + 2000000000;
    while (__atomic_load_n(&counter, __ATOMIC_ACQUIRE) != smp::online_count()) {
        require(clock::now() < limit);
        x86::pause();
    }
}

// Mix per-CPU work with remote frees and simultaneous shootdowns. The test
// checks ownership and reclamation, not just eventual allocation success.
void concurrent(void* pointer) {
    auto& test = *static_cast<Shared*>(pointer);
    require(test.start.wait() == thread::WaitResult::ready);
    const auto cpu = x86::current_cpu().id.value;
    auto* object = static_cast<uint64_t*>(test.cpus[cpu].object);
    require(*object == 0x11223344 + cpu && deallocate(object) && !deallocate(object));
    for (unsigned round = 0; round < 8; ++round) {
        __atomic_add_fetch(&test.ready[round], 1u, __ATOMIC_RELEASE);
        const auto limit = clock::now() + 2000000000;
        while (__atomic_load_n(&test.ready[round], __ATOMIC_ACQUIRE) != smp::online_count()) {
            require(clock::now() < limit);
            x86::pause();
        }
        const uintptr_t address = reinterpret_cast<uintptr_t>(&test);
        x86::IrqGuard guard; // Must service peer requests even for IF-clear callers.
        smp::shootdown(&address, 1, round & 1);
    }
    // Independent mapped extents cross retirement-batch boundaries on all CPUs.
    for (unsigned round = 0; round < 3; ++round) {
        const auto allocation = allocate_pages(129, true);
        require(allocation.base != nullptr);
        require((reinterpret_cast<uintptr_t>(allocation.base) - allocation_base) /
                    (allocation_pages / allocation_arenas * page_size) ==
                cpu % allocation_arenas);
        auto* words = static_cast<volatile uint64_t*>(allocation.base);
        for (size_t i = 0; i < allocation.count * 512; i += 512) {
            require(words[i] == 0);
            words[i] = cpu + i;
        }
        thread::yield();
        for (size_t i = 0; i < allocation.count * 512; i += 512)
            require(words[i] == cpu + i);
        require(free_pages(allocation));
        drain_frame_caches(); // Race remote refills and drains without RPCs.
        // Independent PML4 branches and contended shared ancestors both retire.
        // Place private leaves in the public mapping window. CPUs beyond its
        // branch count reuse a branch at a distinct page offset.
        const auto frame = pages.allocate();
        require(frame != 0);
        constexpr auto branches = (device_mapping_base - mapping_base) >> 39;
        const uintptr_t aliases[] = {
            mapping_base + ((cpu % branches) << 39) + (cpu / branches) * page_size,
            device_mapping_base - (uintptr_t(cpu) + 1) * page_size,
        };
        for (const auto va : aliases) {
            require(map_page({va}, {frame}, Access::read_write));
            *reinterpret_cast<volatile uint64_t*>(va) = cpu + round;
            require(protect_page({va}, Access::read_only));
            Mapping mapping;
            require(query({va}, mapping) && mapping.access == Access::read_only);
            require(*reinterpret_cast<volatile uint64_t*>(va) == cpu + round);
            require(unmap_page({va}) && !query({va}, mapping));
        }
        require(pages.release(frame));
        for (unsigned i = 0; i < 16; ++i) {
            auto* p = allocate(64 + (i % 4) * 700, (i & 1) ? 4096 : 16);
            require(p != nullptr);
            test.cpus[cpu].remote[i] = p;
            *static_cast<uint64_t*>(p) = cpu * 16 + i;
        }
        barrier(test.heap_ready[round]);
        const auto owner = (cpu + 1) % smp::online_count();
        for (unsigned i = 0; i < 16; ++i) {
            auto* p = test.cpus[owner].remote[i];
            require(*static_cast<uint64_t*>(p) == owner * 16 + i);
            require(deallocate(p) && !deallocate(p));
        }
        auto scratch = acquire_scratch(16 + cpu);
        require(scratch.base != nullptr);
        auto* payload = static_cast<uint64_t*>(scratch.base);
        for (size_t j = 0; j < scratch.count * page_size / sizeof(*payload); ++j)
            payload[j] = cpu * 16 + round;
        trim_heap(); // Idle scratch may retire; this borrow must remain live.
        thread::sleep_until(clock::now() + 1000000);
        for (size_t j = 0; j < scratch.count * page_size / sizeof(*payload); ++j)
            require(payload[j] == cpu * 16 + round);
        require(release_scratch(scratch) && !scratch.base);
        barrier(test.heap_done[round]);
    }
}
}

bool scaling_self_test() {
    trim_scratch();
    auto scratch = acquire_scratch(137);
    require(scratch.base && scratch.slot != SIZE_MAX);
    auto stale = scratch;
    require(trim_scratch() == 0); // Borrowed buffers cannot be reclaimed.
    require(release_scratch(scratch));
    const auto warm_shootdowns = smp::shootdown_count();
    const auto warm_hits = scratch_metric(0);
    for (unsigned i = 0; i < 128; ++i) {
        auto reused = acquire_scratch(137);
        require(reused.base == stale.base && !release_scratch(stale));
        require(release_scratch(reused));
    }
    require(smp::shootdown_count() == warm_shootdowns && scratch_metric(0) == warm_hits + 128);
    require(trim_scratch() == 137 && scratch_metric(2) == 0);
    require(!acquire_scratch(SIZE_MAX).base);
    // Simultaneous borrows, including collisions between active generations
    // and lengths. Trimming must discard only returned tokens. Never look
    // through a stale pointer after the slot itself has been freed.
    {
        constexpr unsigned simultaneous = 73;
        OwnedArray<ScratchAllocation> live;
        require(live.allocate(simultaneous));
        for (unsigned i = 0; i < simultaneous; ++i) {
            live[i] = acquire_scratch(i == 3 ? 65 : 1);
            require(live[i].base && live[i].slot != SIZE_MAX);
        }
        const auto released = live[3];
        require(release_scratch(live[3]) && trim_scratch() == 65);
        auto stale_token = released;
        require(!release_scratch(stale_token));
        const auto pinned = simultaneous - 1;
        require(scratch_metric(2) == pinned && !trim_scratch());
        for (unsigned i = 0; i < simultaneous; ++i)
            require(release_scratch(live[i]));
        require(trim_scratch() == pinned && !scratch_metric(2));
    }
    // Earlier small I/O sizes cannot permanently crowd a later workspace out.
    for (unsigned i = 1; i < 20; ++i) {
        auto small = acquire_scratch(i);
        require(small.base && small.slot != SIZE_MAX && release_scratch(small));
    }
    auto bulk = acquire_scratch(137);
    require(bulk.base && bulk.slot != SIZE_MAX && release_scratch(bulk));
    scratch_deny_backing(true);
    bulk = acquire_scratch(137); // A warm mapping works even when growth fails.
    require(bulk.base && release_scratch(bulk));
    require(!acquire_scratch(138).base && !scratch_metric(2));
    {
        vfs::ReadBuffer fallback(65536);
        require(fallback.size() == 4096 && fallback.data());
        fallback.data()[4095] = 0xa5;
    }
    scratch_deny_backing(false);
    trim_scratch();

    // Zero retention is a runtime control: uncached requests still work and
    // release immediately, independent of reserved driver progress resources.
    tunix_sysctl_request setting{};
    setting.version = TUNIX_SYSCTL_VERSION;
    setting.bytes = sizeof(setting);
    setting.operation = TU_SYSCTL_WRITE;
    const char name[] = "vm.scratch_pages";
    for (unsigned i = 0; i < sizeof(name); ++i)
        setting.name[i] = name[i];
    require(tuning::control(setting) == 0);
    auto uncached = acquire_scratch(16);
    require(uncached.base && uncached.slot == SIZE_MAX && !scratch_metric(2));
    require(release_scratch(uncached));
    setting.flags = 0;
    setting.value = setting.initial;
    require(tuning::control(setting) == 0);

    // Force a pending affinity handoff inside an active bulk transaction,
    // including a heap allocation that selected its pool before migration.
    if (smp::online_count() > 1) {
        auto* task = thread::create(
            [](void*) {
                auto scratch = acquire_scratch(137);
                require(scratch.base != nullptr);
                *static_cast<uint64_t*>(scratch.base) = 0x99887766;
                const auto source = x86::current_cpu().id.value;
                const auto target = (source + 1) % smp::online_count();
                x86::CpuBitmap destination;
                require(destination.configure(smp::online_count()));
                destination.set(target);
                MemoryPin pin;
                require(thread::set_affinity(*thread::current(), destination));
                preempt::request();
                auto* object = allocate(129 * page_size);
                require(object && x86::current_cpu().id.value == target);
                require(*static_cast<uint64_t*>(scratch.base) == 0x99887766);
                require(release_scratch(scratch));
                *static_cast<uint64_t*>(object) = 0x55aa;
                require(deallocate(object));
                const auto region = allocate_pages(257, true);
                require(region.base && free_pages(region));
            },
            nullptr, {0});
        require(task &&
                thread::join(*task, clock::now() + 5000000000) == thread::WaitResult::ready);
        require(thread::reap(*task));
    }
    trim_heap();
    drain_frame_caches();
    const auto before = pages.free_pages();
    const auto shadow_tables_before = shadow_backing_table_pages();
    const auto cached = allocate_frame();
    require(cached != 0);
    release_frame(cached);
    require(cached_frames() != 0);
    // A constrained raw request must recover a frame owned by a cache, rather
    // than report false OOM because its bitmap bit is still reserved.
    const auto recovered = pages.allocate(1, 1, cached, cached + page_size);
    require(recovered == cached && pages.release(recovered));
    require(pages.free_pages() == before && !cached_frames());
    const auto requests = smp::shootdown_count();
    const auto allocation = allocate_pages(257, true);
    require(allocation.base != nullptr);
    require(free_pages(allocation));
    const auto batched = smp::shootdown_count() - requests;
    require(batched <= 16); // Bounded batches, not hundreds of per-page broadcasts.
    drain_frame_caches();
    require(pages.free_pages() == before);
    auto* warm = allocate(96);
    require(warm && deallocate(warm));
    const auto warm_requests = smp::shootdown_count();
    for (unsigned i = 0; i < 256; ++i) {
        auto* p = allocate(96);
        require(p && deallocate(p));
    }
    require(smp::shootdown_count() == warm_requests);
    // Even the first and last use of a privately owned one-page heap extent
    // must leave the permanent supervisor mapping alone.
    const auto single_requests = smp::shootdown_count();
    auto* single = allocate(3000);
    require(single && uintptr_t(single) >= direct_base &&
            uintptr_t(single) - direct_base < direct_capacity);
    require(deallocate(single) && smp::shootdown_count() == single_requests);
    KLOG(info, "mm-test", "scratch reuse/retirement/fallback passed");
    Shared test;
    OwnedArray<thread::Thread*> tasks;
    require(tasks.allocate(smp::online_count()) && test.cpus.allocate(smp::online_count()));
    for (unsigned i = 0; i < smp::online_count(); ++i) {
        test.cpus[i].object = allocate(64);
        require(test.cpus[i].object != nullptr);
        *static_cast<uint64_t*>(test.cpus[i].object) = 0x11223344 + i;
        tasks[i] = thread::create(concurrent, &test, {i});
        require(tasks[i] != nullptr);
    }
    test.start.signal();
    for (unsigned i = 0; i < smp::online_count(); ++i) {
        require(thread::join(*tasks[i], clock::now() + 5000000000) == thread::WaitResult::ready);
        require(thread::reap(*tasks[i]));
    }
    tasks.reset();
    test.cpus.reset();
    trim_heap();
    drain_frame_caches();
    // New thread shadows can split a previously untouched direct-map huge
    // page. Those published tables deliberately outlive their shadow frames;
    // account exactly that permanent growth, without tolerating any leaked frame.
    const auto shadow_tables = shadow_backing_table_pages() - shadow_tables_before;
    if (pages.free_pages() + shadow_tables != before || cached_frames())
        KLOG(error, "mm-test", "reclamation before=%u after=%u cached=%u shadow-tables=%u", before,
             pages.free_pages(), uint64_t(cached_frames()), shadow_tables);
    require(pages.free_pages() + shadow_tables == before && !cached_frames());
    KLOG(
        info, "mm",
        "scaling test passed CPUs=%u 257-page alloc/free shootdowns=%u warm-heap shootdowns=0 shadow-tables=%u",
        uint64_t(smp::online_count()), batched, shadow_tables);
    return true;
}
}
#else
namespace kernel::memory {
bool scaling_self_test() {
    return true;
}
}
#endif

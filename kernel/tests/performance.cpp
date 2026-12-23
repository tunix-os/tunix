// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/owned_array.hpp>
#ifdef TUNIX_SHA256_BENCHMARK
#include <tunix/crypto/sha256.hpp>
#endif
#include <kernel/performance.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/wait.hpp>
#include <kernel/smp.hpp>
#include <kernel/heap.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/memory_lock.hpp>
#include <kernel/x86_features.hpp>
#include <kernel/debug.hpp>
#include <kernel/user_regions.hpp>
#include <kernel/user_memory.hpp>

namespace kernel {
namespace {
struct alignas(64) Result {
    uint64_t cycles = 0;
};

thread::Completion start;
bool success;

void empty_irq(x86::InterruptFrame&) {}

// Compare identical software INT dispatch with and without explicit SIMD
// entry preservation. TSC ticks include loop/dispatch overhead, not just the entry stub.
uint64_t irq_cost(bool simd) {
    x86::IrqGuard guard;
    x86::set_interrupt_handler(
        0xf8, empty_irq, simd ? x86::HandlerState::simd : x86::HandlerState::general_registers);
    const auto begin = clock::tsc();
    for (unsigned i = 0; i < 1000; ++i)
        asm volatile("int $0xf8" : : : "memory");
    const auto elapsed = clock::tsc() - begin;
    x86::set_interrupt_handler(0xf8, nullptr);
    return elapsed / 1000;
}

void region_cost() {
    static user::Region nodes[4096];
    user::RegionIndex regions;
    for (size_t i = 0; i < 4096; ++i) {
        nodes[i] = {0x10000 + i * 8192, 0x11000 + i * 8192};
        if (!regions.insert(nodes[i])) {
            debug::panic("perf", "region insertion failed");
        }
    }
    const auto end = nodes[4095].end;
    const auto begin = clock::tsc();
    size_t visits = 0;
    for (unsigned i = 0; i < 10000; ++i) {
        if (regions.find_gap(0x10000, end + 8192, 8192, &visits) != end || visits != 1) {
            debug::panic("perf", "fragmented region search failed");
        }
    }
    KLOG(info, "perf", "4096-region fragmented gap average TSC ticks=%u visits=%u",
         (clock::tsc() - begin) / 10000, uint64_t(visits));
}

struct VmSample {
    user::Space* space;
    uintptr_t address;
    thread::Completion* start;
    uint64_t ticks = 0;
};

void vm_cost() {
    auto* space = user::create_space();
    const auto cpus = smp::online_count();
    const auto base =
        space ? user::map_anonymous(*space, 0, size_t(cpus) * 4096, user::read | user::write) : 0;
    if (!base)
        debug::panic("perf", "VM sample allocation failed");
    thread::Completion gate;
    OwnedArray<VmSample> samples;
    OwnedArray<thread::Thread*> tasks;
    if (!samples.allocate(cpus) || !tasks.allocate(cpus))
        debug::panic("perf", "VM sample storage unavailable");
    for (unsigned cpu = 0; cpu < cpus; ++cpu) {
        samples[cpu] = {space, base + size_t(cpu) * 4096, &gate};
        tasks[cpu] = thread::create(
            [](void* pointer) {
                auto& sample = *static_cast<VmSample*>(pointer);
                uint64_t words[32]{};
                if (!user::copy_to(*sample.space, sample.address, words, sizeof(words)) ||
                    sample.start->wait() != thread::WaitResult::ready)
                    debug::panic("perf", "VM sample preparation failed");
                const auto begin = clock::tsc();
                for (unsigned i = 0; i < 1000; ++i) {
                    words[0] = i;
                    if (!user::copy_to(*sample.space, sample.address, words, sizeof(words)) ||
                        !user::copy_from(*sample.space, words, sample.address, sizeof(words)) ||
                        words[0] != i)
                        debug::panic("perf", "VM checked copy failed");
                }
                sample.ticks = clock::tsc() - begin;
            },
            &samples[cpu], {cpu});
        if (!tasks[cpu])
            debug::panic("perf", "VM sample thread allocation failed");
    }
    gate.signal();
    for (unsigned cpu = 0; cpu < cpus; ++cpu) {
        if (thread::join(*tasks[cpu], clock::now() + 5000000000) != thread::WaitResult::ready ||
            !thread::reap(*tasks[cpu]))
            debug::panic("perf", "VM sample join failed");
        KLOG(info, "perf", "VM shared-space CPU=%u 256-byte copyout/in average TSC ticks=%u",
             uint64_t(cpu), samples[cpu].ticks / 1000);
    }
    user::release_space(*space);
}

#ifdef TUNIX_SHA256_BENCHMARK
// Measure complete messages including padding, erasure and preservation of live
// state. Keep the data resident and serial output outside each timed interval.
void sha256_cost() {
    KLOG(info, "sha256", "placement checkpoint");
    if (!thread::sleep_until(clock::now() + 200000000))
        debug::panic("perf", "SHA-256 placement wait failed");
    KLOG(info, "sha256", "measurement start");
    constexpr size_t large = 1024 * 1024;
    OwnedArray<uint8_t> input;
    if (!input.allocate(large))
        debug::panic("perf", "SHA-256 input allocation failed");
    for (size_t i = 0; i < large; ++i)
        input.data[i] = uint8_t(i * 37);

    struct Case {
        size_t bytes, chunk;
        uint32_t prefix;
    };

    // Compare whole-image input with the page-sized reads of a disk image lease.
    constexpr Case cases[] = {{32, 32, 0xd8d04ea6},      {64, 64, 0x17ff3615},
                              {256, 256, 0xa7f0ce8c},    {4096, 4096, 0xc1c10a74},
                              {large, 4096, 0x4d986380}, {large, large, 0x4d986380}};
    for (auto test : cases) {
        const size_t count = test.bytes < 512 ? 8192 : 4 * large / test.bytes;
        uint8_t digest[32];
        constexpr unsigned samples = 7;
        uint64_t sorted[samples];
        for (unsigned sample = 0; sample <= samples; ++sample) {
            const auto start = clock::now();
            for (size_t i = 0; i < count; ++i) {
                tunix::crypto::Sha256 hash;
                hash.init();
                for (size_t at = 0; at < test.bytes; at += test.chunk)
                    hash.update(input.data + at, test.chunk);
                hash.finish(digest);
                asm volatile("" : : "m"(digest) : "memory");
            }
            const auto elapsed = clock::now() - start;
            uint32_t prefix;
            __builtin_memcpy(&prefix, digest, sizeof(prefix));
            if (__builtin_bswap32(prefix) != test.prefix)
                debug::panic("perf", "SHA-256 digest mismatch");
            if (!sample)
                continue; // Warm up code and input before recording samples.
            KLOG(info, "sha256", "bytes=%u chunk=%u count=%u ns=%u", test.bytes, test.chunk, count,
                 elapsed);
            unsigned at = sample - 1;
            while (at && sorted[at - 1] > elapsed) {
                sorted[at] = sorted[at - 1];
                --at;
            }
            sorted[at] = elapsed;
        }
        const auto median = sorted[samples / 2];
        KLOG(info, "sha256", "median bytes=%u chunk=%u ns/message=%u MiB/s=%u", test.bytes,
             test.chunk, (median + count / 2) / count,
             count * test.bytes * 1000000000 / large / median);
    }
    KLOG(info, "sha256", "benchmark complete");
}
#endif

void run(void*) {
#ifdef TUNIX_SHA256_BENCHMARK
    sha256_cost();
    success = true;
    return;
#endif
    region_cost();
    vm_cost();
    auto fast = irq_cost(false);
    auto simd = irq_cost(true);
    KLOG(info, "perf", "IRQ average TSC ticks: GPR=%u full-state=%u", fast, simd);
    OwnedArray<thread::Thread*> tasks;
    OwnedArray<Result> clocks;
    if (!tasks.allocate(smp::online_count()) || !clocks.allocate(smp::online_count()))
        debug::panic("perf", "clock sample storage unavailable");
    for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
        tasks[cpu] = thread::create(
            [](void* output) {
                if (start.wait() != thread::WaitResult::ready)
                    debug::panic("perf", "clock rendezvous failed");
                preempt::Guard pin;
                const auto begin = clock::tsc();
                for (unsigned i = 0; i < 10000; ++i)
                    (void)clock::now();
                static_cast<Result*>(output)->cycles = clock::tsc() - begin;
            },
            &clocks[cpu], {cpu});
        if (!tasks[cpu])
            debug::panic("perf", "clock task allocation failed");
    }

    // Release all readers after publication, then join before consuming their
    // results. CPU pinning prevents the measurement from changing counters mid-loop.
    start.signal();
    for (unsigned cpu = 0; cpu < smp::online_count(); ++cpu) {
        if (thread::join(*tasks[cpu], clock::now() + 5000000000) != thread::WaitResult::ready ||
            !thread::reap(*tasks[cpu]))
            debug::panic("perf", "clock task failed");
        KLOG(info, "perf", "clock CPU=%u average TSC ticks=%u source=%s", uint64_t(cpu),
             clocks[cpu].cycles / 10000, clock::common_tsc() ? "common-TSC" : "reference");
    }
    const auto checkpoints = memory::memory_checkpoints();
    const auto requests = smp::shootdown_count();
    const auto begin = clock::tsc();
    auto pages = memory::allocate_pages(257, true);
    if (!pages.base || !memory::free_pages(pages))
        debug::panic("perf", "bulk allocation failed");
    KLOG(info, "perf", "257-page alloc/free TSC ticks=%u shootdowns=%u checkpoints=%u",
         clock::tsc() - begin, smp::shootdown_count() - requests,
         memory::memory_checkpoints() - checkpoints);
    auto* warm = memory::allocate(96);
    if (!warm || !memory::deallocate(warm))
        debug::panic("perf", "heap warmup failed");
    const auto warm_begin = clock::tsc();
    for (unsigned i = 0; i < 4096; ++i) {
        auto* object = memory::allocate(96);
        if (!object || !memory::deallocate(object))
            debug::panic("perf", "heap allocation failed");
    }
    KLOG(info, "perf", "warm heap alloc/free average TSC ticks=%u",
         (clock::tsc() - warm_begin) / 4096);
    uint64_t line = 0x55aa;
    x86::prefetch_write(&line);
    x86::flush_cache_range(&line, sizeof(line));
    success = line == 0x55aa;
}
}

bool performance_test() {
    start.reset();
    auto* task = thread::create(run, nullptr, {0});
    if (!task)
        return false;
    x86::enable_interrupts();
    const auto limit = clock::reference_now() + 15000000000ull;
    while (!thread::finished(*task) && clock::reference_now() < limit) {
        if (!thread::run_one())
            asm volatile("pause");
    }
    x86::disable_interrupts();
    return thread::finished(*task) && success && thread::reap(*task);
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu_bitmap.hpp>
#include <kernel/x86_features.hpp>
#include <kernel/cpu.hpp>
#include <kernel/clock.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/thread.hpp>
#include <kernel/wait.hpp>
#include <kernel/smp.hpp>
#include <kernel/debug.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/preempt.hpp>
#include <tunix/crypto/sha256.hpp>
#include <kernel/compression.hpp>

namespace kernel::x86 {
namespace {
void verify(bool ok, unsigned line) {
    if (!ok) {
        KLOG(error, "hardware", "failed line=%u", uint64_t(line));
        debug::panic("hardware", "feature assertion failed");
    }
}

#define check(...) verify(bool(__VA_ARGS__), __LINE__)

// Keep one live thread while moving it between CPUs. This checks both the
// common epoch and the thread-local monotonic floor across actual handoffs.
void clocks() {
    const auto count = smp::online_count();
    CpuBitmap destination;
    check(destination.configure(count));
    const auto reference_start = clock::reference_now(), start = clock::now();
    auto previous = start;
    for (unsigned round = 0; round < count * 8; ++round) {
        const auto target = round % count;
        destination.set(target);
        check(thread::set_affinity(*thread::current(), destination));
        destination.clear(target);
        thread::yield();
        check(current_cpu().id.value == target);
        for (unsigned sample = 0; sample < 1024; ++sample) {
            const auto now = clock::now();
            check(now >= previous);
            previous = now;
        }
        const auto deadline = previous + 1000000;
        check(thread::sleep_until(deadline));
        previous = clock::now();
        check(previous >= deadline);
    }
    const auto elapsed = clock::now() - start;
    const auto reference_elapsed = clock::reference_now() - reference_start;
    const auto error =
        elapsed > reference_elapsed ? elapsed - reference_elapsed : reference_elapsed - elapsed;
    // Calibration uncertainty and VM descheduling at the measurement endpoints.
    check(error <= 2000000 + reference_elapsed / 20);
    KLOG(info, "hardware", "clock source=%s CPUs=%u monotonic/migration/timers=passed drift-ns=%u",
         clock::common_tsc() ? "common-TSC" : "reference", uint64_t(count), error);
    check(thread::set_affinity(*thread::current(), 1));
    thread::yield();
}

constexpr uint64_t address_mask = 0x000ffffffffff000ull;
constexpr uintptr_t test_address = memory::mapping_base + 0x2000000;

uint64_t* test_pte() {
    uint64_t root;
    asm volatile("mov %%cr3,%0" : "=r"(root));
    const unsigned shifts[] = {39, 30, 21, 12};
    for (unsigned shift : shifts) {
        auto* entries = static_cast<uint64_t*>(memory::physical_pointer({root & address_mask}));
        check(entries != nullptr);
        auto* entry = &entries[(test_address >> shift) & 511];
        if (shift == 12)
            return entry;
        check((*entry & 1) && !(*entry & (1u << 7)));
        root = *entry;
    }
    return nullptr;
}

struct TlbProbe {
    uint64_t value = 0;
    bool invpcid = false;
};

void read_alias(void* pointer) {
    static_cast<TlbProbe*>(pointer)->value = *reinterpret_cast<volatile uint64_t*>(test_address);
}

void invalidate_alias(void* pointer) {
    auto& probe = *static_cast<TlbProbe*>(pointer);
    if (probe.invpcid)
        invalidate_context0();
    else
        flush_local_tlb();
    read_alias(pointer);
}

// Warm translations before replacing a test-owned PTE directly. Normal VM
// APIs would flush during mutation and could hide a broken backend under test.
void tlbs() {
    const auto count = smp::online_count();
    const auto a = memory::pages.allocate(), b = memory::pages.allocate();
    check(a && b);
    *static_cast<uint64_t*>(memory::physical_pointer({a})) = 0x1234;
    *static_cast<uint64_t*>(memory::physical_pointer({b})) = 0x5678;
    check(memory::map_page({test_address}, {a}, memory::Access::read_write));
    // This test solely owns the alias and its leaf until unmap. Change the PTE
    // directly so normal map/unmap invalidation cannot conceal a broken flush.
    // No table reclamation or other mutation of this alias runs concurrently.
    auto* entry = test_pte();
    check(entry && !(*entry & (1u << 8)));
    unsigned pcid_cpus = 0, invpcid_cpus = 0;
    for (unsigned cpu = 0; cpu < count; ++cpu) {
        struct State {
            uint64_t cr4, cr3, ssp;
        } state{};

        check(smp::call(
            {cpu},
            [](void* p) {
                auto& s = *static_cast<State*>(p);
                asm volatile("mov %%cr4,%0; mov %%cr3,%1; rdsspq %2"
                             : "=r"(s.cr4), "=r"(s.cr3), "=r"(s.ssp));
            },
            &state));
        const auto& local = cpu_at({cpu});
        check(bool(state.cr4 & (1ull << 17)) == local.pcid_mode && !(state.cr3 & 0xfff));
        check(state.ssp && local.cet_active && (state.cr4 & (1ull << 22)) &&
              (state.cr4 & (1ull << 23)));
        pcid_cpus += local.pcid_mode;
        invpcid_cpus += local.capabilities.invpcid;
    }
    KLOG(info, "hardware", "CET/PKU enabled on all CPUs=%u", uint64_t(count));
    for (unsigned round = 0; round < 8; ++round) {
        const auto frame = round & 1 ? a : b;
        const auto expected = round & 1 ? 0x1234u : 0x5678u;
        TlbProbe probe;
        for (unsigned cpu = 0; cpu < count; ++cpu)
            check(smp::call({cpu}, read_alias, &probe));
        __atomic_store_n(entry, (*entry & ~address_mask) | frame, __ATOMIC_RELEASE);
        if (round & 2) {
            // Exercise the production full local + acknowledged remote flush.
            smp::shootdown();
            for (unsigned cpu = 0; cpu < count; ++cpu) {
                check(smp::call({cpu}, read_alias, &probe));
                check(probe.value == expected);
            }
        } else {
            for (unsigned cpu = 0; cpu < count; ++cpu) {
                // INVPCID type 1 with descriptor PCID=0 is valid even when
                // PCIDE is clear. Test the exact production instruction helper.
                probe.invpcid = cpu_at({cpu}).capabilities.invpcid;
                check(smp::call({cpu}, invalidate_alias, &probe));
                check(probe.value == expected);
            }
        }
    }
    check(memory::unmap_page({test_address}) && memory::pages.release(a) &&
          memory::pages.release(b));
    KLOG(info, "hardware",
         "TLB replacement/shootdown=passed CPUs=%u PCID-active=%u INVPCID-tested=%u",
         uint64_t(count), uint64_t(pcid_cpus), uint64_t(invpcid_cpus));
}

struct IdleProbe {
    uint64_t entries = 0, returns = 0, timers = 0;
};

void sample_idle(void* pointer) {
    auto& probe = *static_cast<IdleProbe*>(pointer);
    auto& cpu = current_cpu();
    probe.entries = __atomic_load_n(&cpu.idle_wait_entries, __ATOMIC_RELAXED);
    probe.returns = __atomic_load_n(&cpu.idle_wait_returns, __ATOMIC_RELAXED);
    probe.timers = cpu.timer_interrupts;
}

// Measure secondary idle entry/return, then trigger RPC, timer, and queued
// thread progress. A capability log alone is not proof that waits resume.
void idle_wakeups() {
    unsigned monitor = 0, halt = 0;
    for (unsigned cpu = 1; cpu < smp::online_count(); ++cpu) {
        IdleProbe before, after;
        check(smp::call({cpu}, sample_idle, &before));
        check(thread::sleep_until(clock::now() + 2000000));
        // RPC forces an IPI wake after giving the secondary time to idle.
        check(smp::call({cpu}, sample_idle, &after));
        check(after.entries > before.entries && after.returns > before.returns);
        unsigned observed = 0;
        auto* task = thread::create(
            [](void* p) {
                const auto cpu = current_cpu().id.value;
                check(thread::sleep_until(clock::now() + 2000000));
                *static_cast<unsigned*>(p) = cpu;
            },
            &observed, {cpu});
        check(task && thread::join(*task, clock::now() + 1000000000) == thread::WaitResult::ready);
        check(observed == cpu && thread::reap(*task));
        check(smp::call({cpu}, sample_idle, &after) && after.timers > before.timers);
        const auto& caps = cpu_at({cpu}).capabilities;
        if (TUNIX_MONITOR_IDLE && caps.arat && (caps.mwait || caps.mwaitx))
            ++monitor;
        else
            ++halt;
    }
    KLOG(info, "hardware", "idle IPI/timer/work wakeups=passed monitor-CPUs=%u halt-CPUs=%u",
         uint64_t(monitor), uint64_t(halt));
}

void run(void*) {
    clocks();
    tlbs();
    idle_wakeups();
}
}

// Called between the register snapshots in xstate_test.S. Keep the caller
// GPR-only even though the rest of the xstate test deliberately compiles SSE.
extern "C" void x86_kernel_simd_probe() {
    // Two batches of unaligned blocks and a tail needing two padding blocks.
    alignas(64) static constexpr uint8_t zeros[1 + 2 * 4096 + 57]{};
    constexpr uint8_t expected[] = {0x6e, 0xd3, 0x81, 0xcc, 0x26, 0xb8, 0x39, 0x51,
                                    0x56, 0x03, 0xcb, 0xf5, 0xcf, 0xce, 0x6d, 0xa2,
                                    0x8d, 0xaf, 0x55, 0x10, 0x81, 0x14, 0xc4, 0x16,
                                    0x6c, 0x7a, 0xe7, 0xec, 0xe3, 0x4e, 0x7d, 0xd6};
    const auto depth = preempt::depth();
    const auto enabled = interrupts_enabled();
    tunix::crypto::Sha256 hash;
    uint8_t digest[32];
    hash.init();
    hash.update(zeros + 1, sizeof(zeros) - 1);
    hash.finish(digest);
    check(vm::compressed::detail::repeated_page(zeros + 1, 0));
    check(depth == preempt::depth() && enabled == interrupts_enabled());
    for (unsigned i = 0; i < sizeof(digest); ++i)
        check(digest[i] == expected[i]);
}

bool hardware_self_test() {
    auto* task = thread::create(run, nullptr, {0});
    if (!task)
        return false;
    enable_interrupts();
    const auto limit = clock::reference_now() + 15000000000ull;
    while (!thread::finished(*task) && clock::reference_now() < limit) {
        if (!thread::run_one())
            pause();
    }
    disable_interrupts();
    return thread::finished(*task) && thread::reap(*task);
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/interrupts.hpp>
#include <kernel/deferred.hpp>
#include <kernel/timer.hpp>
#include <kernel/vm_batch.hpp>
#include <kernel/cpu_topology.hpp>
#include <kernel/cpu_affinity_mask.hpp>
#include <stddef.h>

namespace kernel::user {
struct Space;
}

namespace kernel::x86 {
constexpr uint32_t max_cpus = thread::affinity_bits;

// CpuId is a dense kernel-array index. ApicId is a hardware destination ID;
// the two may differ, especially with sparse firmware topology.
struct CpuId {
    uint32_t value;
};

struct ApicId {
    uint32_t value;
};

struct CpuCapabilities {
    char vendor[13]{};
    // Immutable boot observation, never a substitute for enabled-state checks.
    char brand[48]{};
    uint64_t observation_features = 0;
    bool brand_known = false;
    uint32_t signature = 0;
    uint32_t tsc_denominator = 0, tsc_numerator = 0, crystal_hz = 0;
    bool apic = false, x2apic = false, tsc_deadline = false;
    bool invariant_tsc = false, rdtscp = false, arat = false;
    uint16_t clflush_line_bytes = 0; ///< CPUID.01H reports CLFLUSH granularity in eight-byte units.
    bool pcid = false, invpcid = false, clflushopt = false, prefetchw = false;
    bool erms = false, fsrm = false;
    bool waitpkg = false;
    bool mwait = false, mwaitx = false, mwait_interrupt_break = false;
};

/// Maximum shallow wait per attempt, also programmed into IA32_UMWAIT_CONTROL.
constexpr unsigned monitor_slice_ticks = 4096;

/** Attempt one timed monitor on a pinned word. Caller pins this CPU, leaves
 * interrupts enabled and supplies a positive remaining budget in TSC ticks.
 * False means no timed hardware wait. Always recheck after a wake or IRQ. */
inline bool monitor_slice(const CpuCapabilities& caps, const uint64_t& word, uint64_t expected,
                          uint64_t now, uint64_t budget) {
    const unsigned ticks = budget > monitor_slice_ticks ? monitor_slice_ticks : unsigned(budget);
    if (caps.mwaitx) {
        // AMD takes a relative timeout in EBX. ECX bit 1 enables it and
        // the 0xf0 hint avoids entering an idle C-state for a short wait.
        asm volatile("monitorx" : : "a"(&word), "c"(0), "d"(0) : "memory");
        if (__atomic_load_n(&word, __ATOMIC_ACQUIRE) == expected)
            asm volatile("mwaitx" : : "a"(0xf0), "c"(2), "b"(ticks) : "memory");
    } else if (caps.waitpkg) {
        const auto limit = now + ticks;
        asm volatile("umonitor %0" : : "r"(&word) : "memory");
        if (__atomic_load_n(&word, __ATOMIC_ACQUIRE) == expected)
            asm volatile("umwait %%ecx"
                         :
                         : "a"(unsigned(limit)), "d"(unsigned(limit >> 32)), "c"(0)
                         : "memory", "cc");
    } else {
        return false;
    }
    return true;
}

// The processor reads this exact hardware layout. RSP0 tracks normal
// entry stacks; IST slots supply independent emergency stacks.
struct [[gnu::packed]] Tss {
    uint32_t reserved0;
    uint64_t rsp[3];
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3, iomap_base;
};

static_assert(sizeof(Tss) == 104 && offsetof(Tss, ist) == 36 && offsetof(Tss, iomap_base) == 102);

struct EmergencyStack {
    static constexpr size_t bytes = 16384;
    uint8_t* storage = nullptr;

    uintptr_t guard() const {
        return uintptr_t(storage) - 4096;
    }
};

// Storage and hot state are private to one CPU. Index by dense CpuId, never by
// firmware APIC IDs (which may be sparse). A thread retaining a CpuLocal
// reference across instructions must mask IRQs or disable preemption; ordinary
// runnable threads can migrate at an interrupt return.
struct alignas(4096) CpuLocal {
    CpuLocal* self = nullptr;        // GS:0; install after loading segment selectors.
    uintptr_t entry_stack = 0;       // GS:8, permanent KPTI entry stack.
    uintptr_t user_stack = 0;        // GS:16, scratch used only with IF clear on entry.
    uintptr_t kernel_stack = 0;      // GS:24, current thread stack.
    uint64_t kernel_cr3 = 0;         // GS:32, full root (entry-safe).
    uint64_t user_cr3 = 0;           // GS:40, restricted return root.
    uint64_t entry_flags = 0;        // GS:48, CR3 no-flush when PCIDE is enabled.
    uintptr_t kernel_shadow_top = 0; // GS:56, selected thread's empty supervisor SSP.
    uint64_t cet_active = 0;         // GS:64, bootstrap transition completed.
    uintptr_t entry_shadow_top = 0;  // GS:72, permanent supervisor entry token.
    uint64_t interrupt_ssp[8]{};     // GS:80, hardware IST-indexed shadow pointers.
    uint8_t entry_padding[4096 - 144]{};
    user::Space* user_space = nullptr; // IF-clear root-switch ownership handshake.
    uintptr_t boot_stack_bottom = 0;
    uintptr_t boot_stack_top = 0;
    CpuId id{};
    ApicId apic_id{};
    unsigned interrupt_depth = 0;
    unsigned preempt_count = 0;

    // Pending reschedules are consumed only after the outer IRQ/atomic
    // exclusion ends; draining_work marks the callback execution restriction.
    bool need_resched = false;
    bool draining_work = false;
    irq::DeferredQueue deferred;
    CpuCapabilities capabilities;
    topology::Description topology;

    // Assembly consults handler_state before entering C++; the dispatch
    // table and SIMD opt-in must be updated together with IF clear.
    InterruptHandler handlers[256]{};
    HandlerState handler_state[256]{};
    uint64_t general_interrupts = 0, simd_interrupts = 0;
    void* irq_routes[256]{};
    bool vector_used[256]{};
    bool apic_ready = false, x2apic_mode = false;
    bool pcid_mode = false;
#if TUNIX_SELF_TESTS
    uint64_t idle_wait_entries = 0, idle_wait_returns = 0;
#endif
    uint64_t hardware_interrupts = 0, spurious_interrupts = 0, stray_interrupts = 0,
             apic_errors = 0;

    // Local calibration selects event hardware; the global common clock
    // epoch is separate and published after all CPUs are qualified.
    uint64_t tsc_epoch = 0, clock_epoch = 0, lapic_hz = 0;
    bool use_tsc = false, deadline_timer = false;
    timer::Queue timers;
    uint64_t timer_interrupts = 0, timer_max_lateness = 0;
    uint64_t timer_programmed_deadline = UINT64_MAX;
    bool timer_programmed = false; // Owner CPU, IF clear; invalidated on delivery.
#if TUNIX_PERF_TESTS
    uint64_t timer_programs = 0, timer_reuses = 0, timer_handler_max_ns = 0;
#endif
    bool online = false;
    unsigned memory_pins = 0;
    uint64_t memory_checkpoints = 0;
    memory::VmBatch vm_batch;
    alignas(4096) Tss tss{};
    alignas(16) uint64_t gdt[7]{};
    EmergencyStack emergency[3]{};
    EmergencyStack entry{};
};

static_assert(offsetof(CpuLocal, self) == 0 && offsetof(CpuLocal, entry_stack) == 8 &&
              offsetof(CpuLocal, user_stack) == 16 && offsetof(CpuLocal, kernel_stack) == 24 &&
              offsetof(CpuLocal, kernel_cr3) == 32 && offsetof(CpuLocal, user_cr3) == 40 &&
              offsetof(CpuLocal, entry_flags) == 48 &&
              offsetof(CpuLocal, kernel_shadow_top) == 56 && offsetof(CpuLocal, cet_active) == 64 &&
              offsetof(CpuLocal, entry_shadow_top) == 72 &&
              offsetof(CpuLocal, interrupt_ssp) == 80 && offsetof(CpuLocal, user_space) == 4096);
CpuLocal& bootstrap_cpu();
bool prepare_cpu_locals(unsigned secondary_count);
uintptr_t cpu_directory(size_t& bytes); // Boot-long, page-exclusive KPTI lookup by TSC_AUX.
CpuLocal& cpu_at(CpuId id);
void initialize_cpu_local(CpuLocal& cpu); // IF clear, after GDT load.
void initialize_secondary_interrupts(CpuLocal& cpu, uintptr_t bottom, uintptr_t top);

inline CpuLocal& current_cpu() {
    CpuLocal* cpu;
    asm volatile("movq %%gs:0, %0" : "=r"(cpu) : : "memory");
    return *cpu;
}

bool foundations_self_test();
}

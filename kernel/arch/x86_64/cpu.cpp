// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/virtual_memory.hpp>
#include <tunix/hardware_info.h>
#include <kernel/irq_state.hpp>
#include <kernel/preempt.hpp>
#include <kernel/xstate.hpp>
#include <kernel/thread.hpp>
#include <kernel/cpu_policy.hpp>
#include <kernel/debug.hpp>

extern "C" void x86_syscall_entry();
extern "C" {
__attribute__((section(".entry.data"))) uintptr_t x86_boot_cpu_base = 0;
__attribute__((section(".entry.data"))) uintptr_t* x86_cpu_bases = &x86_boot_cpu_base;
}

namespace kernel::x86 {
namespace {
CpuLocal bsp;

struct alignas(4096) BootStack {
    uint8_t guard[4096];
    uint8_t storage[EmergencyStack::bytes];
};

BootStack boot_stacks[4];
constinit OwnedArray<CpuLocal> secondary_cpus{};
size_t directory_bytes = 0;

struct Cpuid {
    uint32_t a, b, c, d;
};

Cpuid cpuid(uint32_t leaf, uint32_t subleaf = 0) {
    Cpuid r;
    asm volatile("cpuid" : "=a"(r.a), "=b"(r.b), "=c"(r.c), "=d"(r.d) : "a"(leaf), "c"(subleaf));
    return r;
}

void wrmsr(uint32_t index, uint64_t value) {
    asm volatile("wrmsr"
                 :
                 : "c"(index), "a"(uint32_t(value)), "d"(uint32_t(value >> 32))
                 : "memory");
}
}

CpuLocal& bootstrap_cpu() {
    if (!bsp.entry.storage) {
        bsp.entry.storage = boot_stacks[0].storage;
        for (unsigned i = 0; i < 3; ++i)
            bsp.emergency[i].storage = boot_stacks[i + 1].storage;
    }
    return bsp;
}

// AP state and entry stacks are permanent after INIT/SIPI. Reserve each
// stack through the VM so the lower guard has no backing in either KPTI root.
bool prepare_cpu_locals(unsigned aps) {
    if (!aps)
        return true;
    if (!secondary_cpus.allocate(aps))
        return false;
    const auto dir = memory::allocate_pages(((size_t(aps) + 1) * sizeof(uintptr_t) + 4095) / 4096);
    if (!dir.base)
        return false;
    auto* bases = static_cast<uintptr_t*>(dir.base);
    bases[0] = uintptr_t(&bsp);
    for (auto& cpu : secondary_cpus) {
        EmergencyStack* stacks[] = {&cpu.entry, &cpu.emergency[0], &cpu.emergency[1],
                                    &cpu.emergency[2]};
        for (auto* stack : stacks) {
            const auto allocation = memory::allocate_pages(EmergencyStack::bytes / 4096, true);
            if (!allocation.base)
                return false;
            stack->storage = static_cast<uint8_t*>(allocation.base);
        }
    }
    directory_bytes = dir.count * 4096;
    __atomic_store_n(&x86_cpu_bases, bases, __ATOMIC_RELEASE);
    return true;
}

uintptr_t cpu_directory(size_t& bytes) {
    bytes = directory_bytes;
    return uintptr_t(x86_cpu_bases);
}

CpuLocal& cpu_at(CpuId id) {
    return id.value ? secondary_cpus[id.value - 1] : bsp;
}

// GS points to this CPU's state before code uses locks, logging, or xstate.
// Capabilities are local: APs must still pass the shared admission policy.
void initialize_cpu_local(CpuLocal& cpu) {
    cpu.self = &cpu;
    x86_cpu_bases[cpu.id.value] = reinterpret_cast<uintptr_t>(&cpu);
    cpu.kernel_stack = cpu.tss.rsp[0];
    cpu.entry_stack = reinterpret_cast<uintptr_t>(cpu.entry.storage + EmergencyStack::bytes);
    cpu.tss.rsp[0] = cpu.entry_stack;
    asm volatile("mov %%cr3, %0" : "=r"(cpu.kernel_cr3));
    wrmsr(0xc0000103, cpu.id.value); // RDTSCP's trusted CPU index for paranoid entry.
    wrmsr(0xc0000101, reinterpret_cast<uintptr_t>(&cpu)); // IA32_GS_BASE
    wrmsr(0xc0000102, 0);
    wrmsr(0xc0000081, uint64_t(kernel_code_selector) << 32);
    wrmsr(0xc0000082, reinterpret_cast<uintptr_t>(x86_syscall_entry));
    // Mask IF, TF, DF, NT and AC before touching the trusted stack.
    wrmsr(0xc0000084, (1u << 9) | (1u << 8) | (1u << 10) | (1u << 14) | (1u << 18));
    uint32_t efer_low, efer_high;
    asm volatile("rdmsr" : "=a"(efer_low), "=d"(efer_high) : "c"(0xc0000080));
    wrmsr(0xc0000080, (efer_low | uint64_t(efer_high) << 32) | 1); // EFER.SCE.
    auto& caps = cpu.capabilities;
    const auto basic = cpuid(0);
    const uint32_t vendor[] = {basic.b, basic.d, basic.c};
    for (unsigned i = 0; i < 12; ++i)
        caps.vendor[i] = vendor[i / 4] >> ((i % 4) * 8);
    const auto leaf1 = cpuid(1);
    const auto extended_max = cpuid(0x80000000).a;
    if (basic.a < 0xd || extended_max < 0x80000008)
        debug::panic("cpu", "Zen 3/Tiger Lake feature baseline (INVPCID/PKU/SHSTK) required");
    const auto seven = cpuid(7);
    const auto extended_features = cpuid(0x80000001);
    const auto state = cpuid(0xd);
    const auto save_features = cpuid(0xd, 1).a;
    if (!supports_baseline({leaf1.c, leaf1.d, seven.b, seven.c, extended_features.c,
                            extended_features.d, state.a | uint64_t(state.d) << 32, save_features}))
        debug::panic("cpu", "Zen 3/Tiger Lake feature baseline (INVPCID/PKU/SHSTK) required");
    // Copy model text on its owning CPU before publication. Runtime inventory
    // queries never execute CPUID on whichever CPU happens to service a caller.
    if (extended_max >= 0x80000004) {
        for (unsigned i = 0; i < 3; ++i) {
            const auto text = cpuid(0x80000002 + i);
            __builtin_memcpy(caps.brand + i * 16, &text, 16);
        }
        caps.brand_known = true;
    }
    caps.observation_features =
        ((leaf1.c & (1u << 28)) ? TU_DETAIL_AVX : 0) |
        ((seven.b & (1u << 5)) ? TU_DETAIL_AVX2 : 0) |
        ((seven.b & (1u << 16)) ? TU_DETAIL_AVX512F : 0) |
        ((seven.b & (1u << 3)) ? TU_DETAIL_BMI1 : 0) |
        ((seven.b & (1u << 8)) ? TU_DETAIL_BMI2 : 0) |
        ((seven.b & (1u << 19)) ? TU_DETAIL_ADX : 0) | ((seven.b & 1) ? TU_DETAIL_FSGSBASE : 0) |
        ((seven.c & (1u << 3)) ? TU_DETAIL_PKU : 0) |
        ((seven.c & (1u << 7)) ? TU_DETAIL_SHSTK : 0) |
        ((seven.c & (1u << 22)) ? TU_DETAIL_RDPID : 0) |
        ((seven.b & (1u << 9)) ? TU_DETAIL_ERMS : 0) |
        ((seven.d & (1u << 4)) ? TU_DETAIL_FSRM : 0) |
        ((save_features & 2) ? TU_DETAIL_XSAVEC : 0) |
        ((leaf1.c & (1u << 25)) ? TU_DETAIL_AES : 0) | ((seven.b & (1u << 29)) ? TU_DETAIL_SHA : 0);
    // Establish a known CET policy before CR4.CET is enabled after paging.
    // Native user shadow stacks are always on; only PL3_SSP varies by thread.
    wrmsr(0x6a2, 0); // Supervisor activation uses a fresh bootstrap continuation.
    wrmsr(0x6a0, 1); // User SH_STK_EN, never user WRSS or IBT.
    wrmsr(0x6a7, 0);
    caps.signature = leaf1.a;
    caps.apic = leaf1.d & (1u << 9);
    caps.x2apic = leaf1.c & (1u << 21);
    caps.tsc_deadline = leaf1.c & (1u << 24);
    caps.pcid = leaf1.c & (1u << 17);
    caps.invpcid = seven.b & (1u << 10);
    caps.clflush_line_bytes = ((leaf1.b >> 8) & 255) * 8;
    caps.clflushopt = seven.b & (1u << 23);
    caps.prefetchw = extended_features.c & (1u << 8);
    caps.mwait = leaf1.c & (1u << 3);
    caps.mwaitx = extended_features.c & (1u << 29);
    caps.erms = seven.b & (1u << 9);
    caps.fsrm = seven.d & (1u << 4);
    caps.waitpkg = seven.c & (1u << 5);
    // Cap each user wait at 4096 TSC ticks and disallow deeper C0.2. This
    // per-CPU policy is immutable; userspace still supplies a shorter deadline.
    if (caps.waitpkg)
        wrmsr(0xe1, monitor_slice_ticks | 1); // IA32_UMWAIT_CONTROL.

    if (basic.a >= 5)
        caps.mwait_interrupt_break = (cpuid(5).c & 3) == 3;
    cpu.apic_id = {leaf1.b >> 24};

    // Firmware APIC IDs are not scheduler indexes. Prefer full topology IDs
    // over the legacy eight-bit field when the CPU enumerates them.
    if (basic.a >= 0x1f && cpuid(0x1f).b) {
        cpu.apic_id = {cpuid(0x1f).d};
    } else if (basic.a >= 0xb) {
        const auto topology = cpuid(0xb);
        if (topology.b)
            cpu.apic_id = {topology.d};
    }
    if (basic.a >= 6)
        caps.arat = cpuid(6).a & (1u << 2);
    if (basic.a >= 0x15) {
        const auto ratio = cpuid(0x15);
        caps.tsc_denominator = ratio.a;
        caps.tsc_numerator = ratio.b;
        caps.crystal_hz = ratio.c;
    }
    const auto extended = cpuid(0x80000000).a;
    if (extended >= 0x80000001)
        caps.rdtscp = cpuid(0x80000001).d & (1u << 27);
    if (extended >= 0x80000007)
        caps.invariant_tsc = cpuid(0x80000007).d & (1u << 8);
    if (extended >= 0x8000001e && (cpuid(0x80000001).c & (1u << 22)))
        cpu.apic_id = {cpuid(0x8000001e).a};
    cpu.topology = topology::describe(
        [](uint32_t leaf, uint32_t subleaf) {
            const auto r = cpuid(leaf, subleaf);
            return topology::Registers{r.a, r.b, r.c, r.d};
        },
        cpu.apic_id.value);
    xstate::initialize_local();
}
}

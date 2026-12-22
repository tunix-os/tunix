// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/interrupts.hpp>
#include <kernel/cpu.hpp>
#include <kernel/irq_state.hpp>
#include <stddef.h>

extern "C" char stack_top[];
extern "C" void x86_load_gdt(const void* descriptor);

namespace kernel::x86 {
namespace {
struct [[gnu::packed]] TablePointer {
    uint16_t limit;
    uint64_t base;
};

}

// Each CPU needs its own TSS and descriptor storage. Separate IST stacks
// allow emergency entry even when the normal thread stack is damaged.
void initialize_descriptors(CpuLocal& cpu, uintptr_t stack) {
    auto& gdt = cpu.gdt;
    auto& tss = cpu.tss;
    auto& emergency = cpu.emergency;
    // Accessed bits are pre-set; user SS immediately precedes user CS for a
    // future SYSRET layout. The 64-bit TSS descriptor occupies two GDT slots.
    gdt[1] = 0x00af9b000000ffffull;
    gdt[2] = 0x00cf93000000ffffull;
    gdt[3] = 0x00cff3000000ffffull;
    gdt[4] = 0x00affb000000ffffull;
    tss.rsp[0] = stack;
    for (unsigned i = 0; i < 3; ++i)
        tss.ist[i] = reinterpret_cast<uintptr_t>(emergency[i].storage + EmergencyStack::bytes);
    // Offset beyond the TSS limit means no I/O permission bitmap: ring 3 I/O
    // faults with IOPL=0. This is not a zero bitmap (which would grant access).
    tss.iomap_base = sizeof(Tss);
    const auto base = reinterpret_cast<uintptr_t>(&tss);
    gdt[5] = (sizeof(Tss) - 1) | ((base & 0xffffff) << 16) | (0x89ull << 40) |
             (((base >> 24) & 0xff) << 56);
    gdt[6] = base >> 32;
    const TablePointer descriptor{sizeof(gdt) - 1, reinterpret_cast<uintptr_t>(gdt)};
    x86_load_gdt(&descriptor);
}

// RSP0 stays on the isolated per-CPU entry stack. With IF clear, select the
// thread stack to which the trampoline transfers ordinary user frames.
bool set_kernel_entry_stack(uintptr_t top) {
    const bool canonical = top <= 0x00007fffffffffffull || top >= 0xffff800000000000ull;
    if (interrupts_enabled() || !top || (top & 15) || !canonical)
        return false;
    current_cpu().kernel_stack = top;
    return true;
}

bool interrupt_stack_guard(uintptr_t address) {
    // Only the BSP's boot-time stacks belong to the kernel image. AP stacks
    // are managed allocations with unmapped guards from the start.
    auto& bsp = bootstrap_cpu();
    if (address == bsp.entry.guard())
        return true;
    for (const auto& stack : bsp.emergency)
        if (address == stack.guard())
            return true;
    return false;
}

bool on_interrupt_stack(unsigned index, uintptr_t address, size_t bytes) {
    const auto& emergency = current_cpu().emergency;
    if (index >= 3)
        return false;
    const auto begin = reinterpret_cast<uintptr_t>(emergency[index].storage);
    return address >= begin && address <= begin + EmergencyStack::bytes &&
           bytes <= begin + EmergencyStack::bytes - address;
}

bool descriptors_self_test() {
    const auto& gdt = current_cpu().gdt;
    const auto& tss = current_cpu().tss;
    TablePointer descriptor{};
    uint16_t tr, ldt, cs, ss;
    asm volatile("sgdt %0" : "=m"(descriptor));
    asm volatile("str %0; sldt %1; mov %%cs, %2; mov %%ss, %3"
                 : "=r"(tr), "=r"(ldt), "=r"(cs), "=r"(ss));
    return descriptor.base == reinterpret_cast<uintptr_t>(gdt) &&
           descriptor.limit == sizeof(gdt) - 1 && tr == tss_selector && ldt == 0 &&
           cs == kernel_code_selector && ss == kernel_data_selector &&
           ((gdt[5] >> 40) & 15) == 11 && // LTR marked the TSS busy.
           tss.iomap_base == sizeof(Tss) && tss.rsp[0] == current_cpu().entry_stack;
}
}

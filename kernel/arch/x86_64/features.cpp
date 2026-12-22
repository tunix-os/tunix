// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/x86_features.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/cpu.hpp>
#include <kernel/irq_state.hpp>

namespace kernel::x86 {

void copy_ram(void* destination, const void* source, size_t bytes) {
    bool erms, fsrm;
    {
        IrqGuard guard;
        const auto& caps = current_cpu().capabilities;
        erms = caps.erms;
        fsrm = caps.fsrm;
    }
    // Migration after the snapshot can only change tuning, not legality.
    copy_ram_policy(destination, source, bytes, erms, fsrm);
}

// Kernel tag 0 and user tag 1 are recycled per CPU at scheduler admission.
// PCID admission is independent of INVPCID; enabling PCIDE requires CR3[11:0]=0.
void initialize_pcid() {
    auto& cpu = current_cpu();
    uint64_t protection;
    asm volatile("mov %%cr4, %0" : "=r"(protection));
    asm volatile("mov %0, %%cr4"
                 :
                 : "r"(protection | (1ull << 20) | (1ull << 21) | (1ull << 23))
                 : "memory");
    asm volatile("mov %%cr3, %0" : "=r"(cpu.kernel_cr3));
    if (!cpu.capabilities.pcid)
        return;
    uint64_t root, cr4;
    asm volatile("mov %%cr3,%0; mov %%cr4,%1" : "=r"(root), "=r"(cr4));
    if (root & 0xfff)
        return;
    asm volatile("mov %0,%%cr4" : : "r"(cr4 | (1ull << 17)) : "memory");
    cpu.pcid_mode = true;
    cpu.entry_flags = 1ull << 63;
}

// Type 1 invalidates non-global translations for PCID 0. The architecture
// also permits that zero descriptor with PCIDE clear when INVPCID is supported.
void invalidate_context0() {
    const struct {
        uint64_t pcid, address;
    } descriptor{0, 0};

    asm volatile("invpcid %0,%1" : : "m"(descriptor), "r"(uint64_t(1)) : "memory");
}

namespace {
void invalidate_tag(uint64_t tag, uint64_t address = 0, uint64_t kind = 1) {
    const struct {
        uint64_t pcid, address;
    } descriptor{tag, address};

    asm volatile("invpcid %0,%1" : : "m"(descriptor), "r"(kind) : "memory");
}

}

void recycle_user_tag() {
    if (!current_cpu().pcid_mode)
        return;
    invalidate_tag(1);
}

// Both KPTI contexts may cache the shared lower tables. Kernel mutations also
// invalidate both: only permanent entry mappings exist in the restricted half.
void flush_local_tlb() {
    const auto& cpu = current_cpu();
    invalidate_tag(0);
    if (cpu.pcid_mode)
        invalidate_tag(1);
}

void invalidate_page(uintptr_t address) {
    const auto& cpu = current_cpu();
    asm volatile("invlpg (%0)" : : "r"(address) : "memory");
    if (cpu.pcid_mode)
        invalidate_tag(1, address, 0);
}

// Mask IF while consulting CPU-local capability state; an interrupt-return
// migration must not pair one CPU's capability check with another's instruction.
void prefetch_write(const void* pointer) {
    IrqGuard guard;
    if (current_cpu().capabilities.prefetchw)
        asm volatile("prefetchw (%0)" : : "r"(pointer));
    else
        asm volatile("prefetcht0 (%0)" : : "r"(pointer));
}

// Fence the selected cache-flush instruction before returning. This helper
// requires valid mapped storage and is not a persistent-memory durability API.
void flush_cache_line(const void* pointer) {
    IrqGuard guard;
    if (current_cpu().capabilities.clflushopt) {
        asm volatile("clflushopt (%0); sfence" : : "r"(pointer) : "memory");
    } else
        asm volatile("clflush (%0); mfence" : : "r"(pointer) : "memory");
}
}

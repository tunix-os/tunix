#include <kernel/x86_features.hpp>
#include <kernel/cpu.hpp>
#include <kernel/irq_state.hpp>

namespace kernel::x86 {

// Kernel tag 0 and user tag 1 are recycled per CPU at scheduler admission.
// PCID admission is independent of INVPCID; enabling PCIDE requires CR3[11:0]=0.
void initialize_pcid() {
    auto& cpu = current_cpu();
    uint64_t protection;
    asm volatile("mov %%cr4, %0" : "=r"(protection));
    asm volatile("mov %0, %%cr4" : : "r"(protection | (1ull << 20) | (1ull << 21)) : "memory");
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

// Kernel execution always uses tag 0. With no INVPCID, clearing PCIDE flushes
// every non-global tag without executing C++ under a restricted user root.
void flush_tags_without_invpcid() {
    IrqGuard guard;
    auto& cpu = current_cpu();
    const auto entry_flags = cpu.entry_flags;
    // An IST entry can interrupt the PCIDE-clear window during an exec root
    // transition. It must not set CR3.NOFLUSH while PCIDE is clear.
    cpu.entry_flags = 0;
    uint64_t cr4;
    asm volatile("mov %%cr4,%0" : "=r"(cr4));
    asm volatile("mov %0,%%cr4; mov %1,%%cr4" : : "r"(cr4 & ~(1ull << 17)), "r"(cr4) : "memory");
    cpu.entry_flags = entry_flags;
}
}

void recycle_user_tag() {
    if (!current_cpu().pcid_mode)
        return;
    if (current_cpu().capabilities.invpcid)
        invalidate_tag(1);
    else
        flush_tags_without_invpcid();
}

// Both KPTI contexts may cache the shared lower tables. Kernel mutations also
// invalidate both: only permanent entry mappings exist in the restricted half.
void flush_local_tlb() {
    const auto& cpu = current_cpu();
    if (cpu.capabilities.invpcid) {
        invalidate_tag(0);
        if (cpu.pcid_mode)
            invalidate_tag(1);
    } else if (cpu.pcid_mode) {
        flush_tags_without_invpcid();
    } else {
        uint64_t root;
        asm volatile("mov %%cr3,%0; mov %0,%%cr3" : "=r"(root) : : "memory");
    }
}

void invalidate_page(uintptr_t address) {
    const auto& cpu = current_cpu();
    if (cpu.pcid_mode && !cpu.capabilities.invpcid) {
        flush_tags_without_invpcid();
        return;
    }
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

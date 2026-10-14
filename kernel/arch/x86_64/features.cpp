#include <kernel/x86_features.hpp>
#include <kernel/cpu.hpp>
#include <kernel/irq_state.hpp>

namespace kernel::x86 {
void initialize_pcid() {
    auto& cpu = current_cpu();
    if (!cpu.capabilities.pcid || !cpu.capabilities.invpcid) return;
    uint64_t root, cr4;
    asm volatile("mov %%cr3,%0; mov %%cr4,%1" : "=r"(root), "=r"(cr4));
    if (root & 0xfff) return;
    asm volatile("mov %0,%%cr4" : : "r"(cr4 | (1ull << 17)) : "memory");
    cpu.pcid_mode = true;
}
void invalidate_context0() {
    const struct { uint64_t pcid, address; } descriptor{0, 0};
    asm volatile("invpcid %0,%1" : : "m"(descriptor), "r"(uint64_t(1)) : "memory");
}
void flush_local_tlb() {
    if (current_cpu().pcid_mode) invalidate_context0();
    else {
        uint64_t root;
        asm volatile("mov %%cr3,%0; mov %0,%%cr3" : "=r"(root) : : "memory");
    }
}
void prefetch_write(const void* pointer) {
    IrqGuard guard;
    if (current_cpu().capabilities.prefetchw) asm volatile("prefetchw (%0)" : : "r"(pointer));
    else asm volatile("prefetcht0 (%0)" : : "r"(pointer));
}
void flush_cache_line(const void* pointer) {
    IrqGuard guard;
    if (current_cpu().capabilities.clflushopt) {
        asm volatile("clflushopt (%0); sfence" : : "r"(pointer) : "memory");
    } else asm volatile("clflush (%0); mfence" : : "r"(pointer) : "memory");
}
}

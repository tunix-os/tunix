#pragma once

namespace kernel::x86 {
void initialize_pcid();     // IF clear, runtime CR3 installed; PCID 0 only for now.
void flush_local_tlb();     // Current kernel context; no global mappings enabled.
void invalidate_context0(); // Requires INVPCID; valid with PCIDE clear too; no global mappings.
bool hardware_self_test();  // Boot tests after workers start; IF clear on entry/return.
void prefetch_write(const void* pointer);   // Valid mapped kernel storage only.
void flush_cache_line(const void* pointer); // Flush + completion fence, not persistence.
}

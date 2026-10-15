#pragma once
#include <stdint.h>

namespace kernel::x86 {
void initialize_pcid();                  // IF clear, runtime CR3 installed; also enables SMEP/SMAP.
void recycle_user_tag();                 // IF clear, before assigning user tag 1 to a space.
void invalidate_page(uintptr_t address); // Both KPTI tags, capability-gated backend.
void flush_local_tlb();                  // Both KPTI tags; no global mappings enabled.
void invalidate_context0(); // Requires INVPCID; valid with PCIDE clear too; no global mappings.
bool hardware_self_test();  // Boot tests after workers start; IF clear on entry/return.
void prefetch_write(const void* pointer);   // Valid mapped kernel storage only.
void flush_cache_line(const void* pointer); // Flush + completion fence, not persistence.
}

#pragma once
#include <kernel/memory.hpp>

namespace kernel::x86 {
bool initialize_paging(const memory::BootInfo& boot, memory::Range info);
bool paging_self_test();
uint64_t prepare_ap_trampoline(); // Returns a temporary CR3 below 4 GiB.
void finish_ap_trampoline(uint64_t temporary_root);
}

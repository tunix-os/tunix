#pragma once
#include <kernel/iommu.hpp>

namespace kernel::iommu {
// Boot-owned normal runtime; no device grants or laboratory transactions.
bool initialize_platform();
bool platform_dma_active();
bool platform_interrupts_active();

// Shared activation sequence. Caller has completed whole-unit handoff, runs
// in a BSP-pinned ordinary thread and retains all engines/plan until shutdown.
bool initialize_interrupts(Engine*, size_t, const TakeoverPlan&, bool runtime_paused = false);

}

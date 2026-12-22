// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/iommu_fault_intake.hpp>
#include <assert.h>
#include <stdio.h>

int main() {
    kernel::iommu::FaultIntake state;
    assert(!state.active());
    const auto irq = state.begin();
    assert(irq && state.active());
    const auto drain = state.begin();
    assert(drain > irq && !state.finish(irq) && state.active());
    const auto next_irq = state.begin();
    assert(next_irq > drain && !state.finish(drain) && state.active());
    const auto next_drain = state.begin();
    assert(state.finish(next_drain) && !state.active());
    // Late cleanup of an old drain cannot clear a new notification, even after
    // the old epoch completed successfully. Zero never authorizes completion.
    state.begin();
    assert(!state.finish(next_drain) && !state.finish(0) && state.active());
    puts("iommu: stale fault drains preserve newer IRQ attribution");
}

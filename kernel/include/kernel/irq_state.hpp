// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::x86 {
// Only IF is restored, not arithmetic flags, IOPL, or DF. Not an SMP lock.
// Restoring IF services pending reschedules at safe boundaries.
// Use after CPU-local GS initialization; blocking with IF clear is forbidden.
struct IrqState {
    uint64_t flags;
};

IrqState irq_save();
void irq_restore(IrqState state);
bool interrupts_enabled();

class IrqGuard {
public:
    IrqGuard() : state_(irq_save()) {}

    ~IrqGuard() {
        irq_restore(state_);
    }

    IrqGuard(const IrqGuard&) = delete;
    IrqGuard& operator=(const IrqGuard&) = delete;

private:
    IrqState state_;
};
}

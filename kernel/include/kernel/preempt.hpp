// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::preempt {
// CPU-local nesting, usable after GS initialization. Does not mask interrupts.
void disable();
void enable();
unsigned depth();
bool pending();
void request();    // Current CPU only; remote requests must use an IPI/mailbox.
bool can_block();  // Thread context, IF set, no locks/IRQ/deferred work.
void checkpoint(); // Service a request at a safe process-context boundary.

// Use lexical scope for balanced CPU pinning. This guard does not make an
// IRQ-shared data structure safe; such access also needs interrupt exclusion.
class Guard {
public:
    Guard() {
        disable();
    }

    ~Guard() {
        enable();
    }

    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};
}

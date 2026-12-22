// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::acpi {
// Per-source IRQ accounting. Caller serializes (BSP IRQ context); no clock reads
// or synchronization here. A backwards epoch fails closed.
struct EventBudget {
    uint64_t epoch = 0, count = 0;
    bool initialized = false;

    bool accept(uint64_t now, uint64_t interval, uint64_t limit) {
        if (!interval || !limit || (initialized && now < epoch)) {
            return false;
        }
        if (!initialized || now - epoch >= interval) {
            initialized = true;
            epoch = now;
            count = 0;
        }
        if (count >= limit) {
            return false;
        }
        ++count;
        return true;
    }
};
}

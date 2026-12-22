// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::device {
// Caller serializes against IRQ publication. A coalesced notification is a
// reason to inspect device queues, never a completion count. Storage is bounded.
struct Event {
    uint64_t sequence = 0;
    bool pending = false, terminal = false;

    bool publish() {
        if (terminal || pending) {
            return false;
        }
        if (sequence == UINT64_MAX) {
            terminal = true;
            return false;
        }
        ++sequence;
        pending = true;
        return true;
    }

    bool acknowledge(uint64_t observed) {
        if (terminal || !pending || observed != sequence) {
            return false;
        }
        pending = false;
        return true;
    }

    void revoke() {
        terminal = true;
    }

    bool readable() const {
        return pending || terminal;
    }
};
}

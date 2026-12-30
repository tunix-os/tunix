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
    bool rescan = false;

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

    enum class Edge { wake, throttle, coalesced, stopped };

    /** For a persistent queue on a dedicated MSI-X route. The first edge
     * leaves the route armed. A second may follow the owner's last scan, so
     * save one more notification and mask the vector. In-flight messages
     * up to the mask readback are covered by that same scan. */
    Edge queue_edge() {
        if (terminal || !pending)
            return publish() ? Edge::wake : Edge::stopped;
        if (rescan)
            return Edge::coalesced;
        rescan = true;
        return Edge::throttle;
    }

    /** Claim only the observed sequence. Publish any deferred scan before
     * the caller resumes delivery. Exhaustion leaves the vector masked. */
    bool acknowledge(uint64_t observed) {
        if (terminal || !pending || observed != sequence) {
            return false;
        }
        pending = false;
        if (rescan) {
            rescan = false;
            publish();
        }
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

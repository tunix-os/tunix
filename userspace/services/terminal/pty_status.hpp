// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/pty_service.h>

namespace terminal_service {
/** Single-owner readiness publication. The status word is observation, never
 * access authority. The kernel increments watch.waiters with a full fence before
 * checking status or parking. Return true only when a kernel wake is needed.
 * @see [PTY readiness and lifetimes](pty.md) */
class PtyPublication {
    uint32_t ready_ = UINT32_MAX, flags_ = UINT32_MAX;

public:
    bool update(const tunix_pty_watch& watch, tunix_pty_status& status, uint32_t ready,
                uint32_t flags) {
        if (ready == ready_ && flags == flags_)
            return false;
        __atomic_store_n(&status.lflag, flags, __ATOMIC_RELEASE);
        // Store/load ordering on both sides forbids the producer missing a
        // newly armed observer while that observer still sees old readiness.
        __atomic_exchange_n(&status.readable, ready, __ATOMIC_SEQ_CST);
        ready_ = ready;
        flags_ = flags;
        return __atomic_load_n(&watch.waiters, __ATOMIC_ACQUIRE) != 0;
    }
};
}

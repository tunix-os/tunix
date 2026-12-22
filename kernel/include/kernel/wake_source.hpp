// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::sched {

/**
 * Kernel-owned event source with one active owner incarnation. The source must
 * outlive its wait queue and any queued dispatch tickets. Ownership publication
 * is serialized by its subsystem. Admission is serialized by its wait queue.
 */
class WakeSource {
public:
    static constexpr uint64_t interval_ns = 2000000;
    static constexpr uint64_t lifetime_ns = 1000000;

    void bind(uint64_t owner) {
        __atomic_store_n(&owner_, owner, __ATOMIC_RELEASE);
    }

    uint64_t owner() const {
        return __atomic_load_n(&owner_, __ATOMIC_ACQUIRE);
    }

    bool owns(uint64_t identity) const {
        return identity && identity == owner();
    }

    uint64_t admit(uint64_t owner, uint64_t now) {
        if (!owns(owner) || now < next_ || now > UINT64_MAX - interval_ns)
            return 0;
        // Owner replacement never resets the physical source's budget.
        next_ = now + interval_ns;
        return now + lifetime_ns;
    }

private:
    uint64_t owner_ = 0;
    uint64_t next_ = 0;
};

/// Source and owner enrolled by the current sleeping thread.
struct WakeEnrollment {
    const WakeSource* source = nullptr;
    uint64_t owner = 0;
};

/// One bounded dispatch preference carried from the wait queue to its CPU.
struct WakeTicket {
    WakeEnrollment enrollment;
    uint64_t expires = 0;

    bool live(uint64_t now) const {
        return now < expires && enrollment.source && enrollment.source->owns(enrollment.owner);
    }
};

}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::iommu {
// No write callback: this interface can collect evidence, never transfer ownership.
struct RegisterReader {
    void* context;
    bool (*read)(void*, unsigned offset, unsigned width, uint64_t&);
};

struct IntelSnapshot {
    uint32_t version = 0, status = 0, fault_status = 0;
    uint64_t capability = 0, extended = 0, root = 0, queue = 0, interrupts = 0;

    bool firmware_active() const {
        return status & 0xff800000u;
    }
};

// Samples immutable capabilities and stable engine controls, not live queues or
// fault records. A changing status/root/table pointer rejects the snapshot.
bool survey_intel(RegisterReader, IntelSnapshot&);

}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::memory {
// The pinned CPU slot owns unpublished table frames and deferred retirement.
// Recycling retired frames must follow a completed acknowledged shootdown.
struct alignas(64) VmBatch {
    unsigned depth = 0;
    uint64_t domains = 0;
    uint64_t prepared[3]{};
    size_t prepared_count = 0;
    uintptr_t addresses[32]{};
    uint64_t retired[128]{};
    size_t count = 0, retired_count = 0;
    bool full = false;
    bool preemptible = false;
};
}

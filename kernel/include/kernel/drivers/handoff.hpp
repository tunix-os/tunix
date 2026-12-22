// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::device {
// Leaf control protocols for trusted providers. Before calling stop(), the
// provider must own configuration, complete BAR extents and the affected group,
// retire all software submissions, and establish firmware/platform ownership.
// Success proves controller stop only: PCI IRQ retirement, BME containment,
// IOMMU drains and backing lifetime remain separate provider obligations.
struct ControllerReader {
    void* context;
    uint32_t bytes;
    bool (*read)(void*, uint32_t offset, uint32_t&);
};

struct ControllerControl {
    ControllerReader registers;
    bool (*write)(void*, uint32_t offset, uint32_t);
    uint64_t (*now)(void*); // Monotonic nanoseconds.
    void (*pause)(void*);   // Ordinary-thread bounded wait; no external locks.
};

/// Adapt an owned, mapped register range to the sleepable retirement protocols.
ControllerControl mapped_controller(void* base, uint32_t bytes);

struct NvmeState {
    uint32_t capability_low = 0, capability_high = 0, version = 0;
    uint32_t command = 0, status = 0;
};

struct XhciState {
    uint32_t version_length = 0, operation = 0, command = 0, status = 0;
    uint32_t legacy = 0, legacy_support = 0, legacy_control = 0;
};

bool inspect_nvme(ControllerReader, NvmeState&);
bool inspect_xhci(ControllerReader, XhciState&);

enum class StopState { empty, refused, retained, stopped };
enum class StopError { none, invalid, read, write, timeout, fatal, changed };

struct ControllerStop {
    StopState state = StopState::empty;
    StopError error = StopError::none;
    uint32_t last_status = 0;
    bool published = false;
};

// Single-use records. Publication is latched BEFORE a write callback, including
// failed writes. Failure never rolls back semaphores/queues or releases backing.
// No force-takeover on BIOS refusal, abrupt NVMe shutdown, or reset of media.
/// Drain implemented AHCI ports while preserving media and link state.
bool stop_ahci(ControllerControl, ControllerStop&);
bool stop_nvme(ControllerControl, ControllerStop&);
bool stop_xhci(ControllerControl, ControllerStop&);

// Platform-owned HPET block, with firmware event ownership already retired.
// Disables all timer interrupts without stopping the shared main counter.
// No time/pause callbacks are needed. The same single-use/retention rules apply.
bool stop_hpet_interrupts(ControllerControl, ControllerStop&);
}

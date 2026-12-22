// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci.hpp>
#include <kernel/device_resources.hpp>

namespace kernel::pci {
// Narrow kernel-only programming transport, separate from inventory Config.
// The adapter must hold exclusive device ownership and establish device-specific
// quiescence before entering. Clearing BME is not that proof.
struct ConfigWriter {
    Config config;
    bool (*write)(void*, Address, uint16_t, unsigned, uint32_t);
};

struct Bar {
    device::Range range;
    uint8_t index;
    bool io, wide, prefetch;
};

struct BarProbe {
    Address address;
    uint32_t identity, saved[6];
    uint16_t command;
    Bar bars[6];
    size_t count;
    bool published, disabled, uncertain;
};
enum class ProbeError { none, invalid, active, inaccessible, malformed, restoration };
// Keeps decoding disabled after restoring and verifying the original BAR values.
// Caller reserves every decoded extent before restore_decoding(). On failure,
// published/uncertain describe retained hardware obligations, not a free ticket.
ProbeError probe_quiescent(ConfigWriter, Address, BarProbe&);
bool restore_decoding(ConfigWriter, BarProbe&);
}

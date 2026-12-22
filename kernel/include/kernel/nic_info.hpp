// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_provider.hpp>
#include <tunix/device.h>

namespace kernel::device::nic {
/** Current Ethernet drivers negotiate the ordinary 1500-byte payload and
 * 14-byte Ethernet header. The FCS stays on the device. */
inline bool describe(uint64_t mac, unsigned pairs, unsigned rx_depth, unsigned tx_depth,
                     tunix_device_request& info) {
    if (!mac || !pairs)
        return false;
    info.argument = mac;
    info.bytes = 1514;
    info.sequence = pairs;
    info.mapping[0] = rx_depth;
    info.mapping[1] = tx_depth;
    return true;
}

template <uint64_t (*read_mac)(volatile uint32_t*)>
bool single_queue(volatile uint32_t* registers, const QueueGeometry&, tunix_device_request& info) {
    return describe(read_mac(registers), 1, 0, 0, info);
}
}

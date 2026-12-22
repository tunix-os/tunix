// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci.hpp>
#include <kernel/drivers/intel_stolen.hpp>
#include <kernel/drivers/rtl8169.hpp>

namespace kernel::iommu::dmar {
enum class Kind { host, graphics, xhci, nvme, bridge, espi, nic, inactive };

struct Device {
    Kind kind;
    const uint32_t* bar_bytes = nullptr; ///< Device layout needed for live retained apertures.
};

inline uint16_t requester(const pci::Function& f) {
    return (uint16_t(f.address.bus) << 8) | (f.address.device << 3) | f.address.function;
}

inline const Device* profile(const pci::Function& f) {
    if (f.ambiguous_capabilities)
        return nullptr;
    static constexpr Device nvme{Kind::nvme}, xhci{Kind::xhci};
    if (!(f.header & 0x7f)) {
        if ((f.class_revision >> 8) == 0x010802)
            return &nvme;
        if ((f.class_revision >> 8) == 0x0c0330)
            return &xhci;
    }
    static constexpr Device bridge{Kind::bridge}, inactive{Kind::inactive};
    if ((f.header & 0x7f) == 1)
        return (f.class_revision >> 8) == 0x060400 && f.capabilities[pci::pcie] ? &bridge : nullptr;
    if (f.header & 0x7f)
        return nullptr;
    const unsigned cls = f.class_revision >> 8;
    if (device::intel_gop::matches_gpu(f)) {
        static constexpr Device gpu{Kind::graphics};
        return &gpu;
    }
    if (device::rtl8169::matches_mac(f)) {
        static constexpr Device nic{Kind::nic, device::rtl8169::bar_bytes};
        return &nic;
    }
    if (cls == 0x060000 && f.parent == SIZE_MAX) {
        if ((f.command & 7) && !device::intel_gop::matches_host(f))
            return nullptr;
        for (auto bar : f.bars)
            if (bar)
                return nullptr;
        static constexpr Device host{Kind::host};
        return &host;
    }
    if (cls == 0x060100 && f.vendor == 0x8086 && f.device_id == 0x5481) {
        static constexpr Device espi{Kind::espi};
        return &espi;
    }
    // Ordinary unbound endpoints require live containment evidence. Host,
    // display and bridge functions need their own preservation protocols.
    if ((f.class_revision >> 24) != 0x06 && (f.class_revision >> 24) != 0x03)
        return &inactive;
    return nullptr;
}

/** Verify every forwarding gate before enabling an exclusively routed endpoint.
 * A root-bus function has no upstream gate. Parent indices decrease along the
 * enumerated path, so malformed cycles cannot turn into a config-space walk.
 */
inline bool device_upstream(const pci::Inventory& inventory, size_t index, Kind kind,
                            size_t& parent) {
    if (inventory.count > inventory.functions.size || index >= inventory.count)
        return false;
    const auto& f = inventory.functions[index];
    const auto* d = profile(f);
    if (!d || d->kind != kind || (kind != Kind::nvme && kind != Kind::nic))
        return false;
    auto child = index;
    while (inventory.functions[child].parent != SIZE_MAX) {
        const auto& node = inventory.functions[child];
        const size_t upstream = node.parent;
        if (upstream >= child)
            return false;
        const auto& bridge = inventory.functions[upstream];
        const auto* b = profile(bridge);
        if (!b || b->kind != Kind::bridge || bridge.address.segment != f.address.segment ||
            bridge.secondary != node.address.bus || bridge.subordinate < f.address.bus ||
            bridge.secondary > bridge.subordinate || bridge.address.bus >= bridge.secondary)
            return false;
        for (size_t i = 0; i < inventory.count; ++i)
            if (i != child && inventory.functions[i].parent == upstream)
                return false;
        child = upstream;
    }
    parent = f.parent;
    return true;
}

inline bool nvme_upstream(const pci::Inventory& inventory, size_t index, size_t& parent) {
    return device_upstream(inventory, index, Kind::nvme, parent);
}

inline bool nic_upstream(const pci::Inventory& inventory, size_t index, size_t& parent) {
    return device_upstream(inventory, index, Kind::nic, parent);
}

// Pure command preparation, not acquisition authority. The caller already owns
// complete resources and has masked interrupts. Do not wake D3 or adopt DMA
// from an endpoint whose CPU decoding is disabled. Leave active, decoded DMA
// running until the controller stop protocol drains it.
inline bool nic_decode_command(const pci::Function& f, uint32_t command, uint32_t power,
                               uint16_t& output) {
    const auto* d = profile(f);
    if (!d || d->kind != Kind::nic || f.class_revision != 0x02000015 || command >= 0xffff ||
        power >= 0xffff || (power & 3) || (!(command & 2) && (command & 4)))
        return false;
    output = uint16_t(command | 2u);
    return true;
}

// Require the catalog's complete ACS boundary; do not enable peer egress.
inline bool nic_acs_control(uint32_t acs, uint16_t& output) {
    if ((acs & 0x1f) != 0x1f || ((acs >> 16) & 0x40))
        return false;
    output = uint16_t((acs >> 16) | 0x1f);
    return true;
}

// D3hot and disabled decode permit a firmware-suspended endpoint to retain
// unassigned BARs. Never wake it or write sizing masks to sleeping hardware.
inline bool sleeping_unassigned_bar(const pci::Function& f, uint32_t command, uint32_t power,
                                    uint64_t base) {
    const auto* d = profile(f);
    if (!d || d->kind != Kind::inactive || base || command >= 0xffff || (command & 3) ||
        power >= 0xffff || (power & 3) != 3)
        return false;
    for (unsigned i = 0; i < 6; ++i) {
        const auto raw = f.bars[i];
        if ((raw & 1) ? (raw & ~1u) : (raw & ~12u))
            return false;
        if ((raw & 7) == 4 && (++i == 6 || f.bars[i]))
            return false;
    }
    return true;
}

// Preserve the complete discovered command word, including firmware SERR
// policy. Only the low decoding/master bits have a fixed board requirement.
inline bool configuration_host_master(const pci::Function& f, uint32_t command) {
    const auto* d = profile(f);
    return d && d->kind == Kind::host && device::intel_gop::matches_host(f) && (command & 7) == 6 &&
           command == f.command;
}
}

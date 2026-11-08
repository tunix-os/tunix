#pragma once
#include <kernel/pci.hpp>

namespace kernel::platform::azw_n100 {
enum class Kind { host, graphics, xhci, nvme, sleeping_lpss, bridge, espi, nic, inactive };

struct Device {
    uint16_t requester, vendor, product;
    Kind kind;
    uint32_t bar_bytes[6];
};

// This is an explicitly selected board qualification profile, not a generic
// Intel allowlist. BAR addresses come from live discovery, never this table.
inline constexpr Device devices[] = {
    {0x000, 0x8086, 0x461c, Kind::host, {}},
    {0x010, 0x8086, 0x46d1, Kind::graphics, {16u << 20, 0, 256u << 20, 0, 64, 0}},
    {0x068, 0x8086, 0x464e, Kind::xhci, {65536}},
    {0x0a0, 0x8086, 0x54ed, Kind::xhci, {65536}},
    {0x0a2, 0x8086, 0x54ef, Kind::inactive, {16384, 0, 4096}},
    {0x0a3, 0x8086, 0x54f0, Kind::inactive, {16384}},
    {0x0a8, 0x8086, 0x54e8, Kind::sleeping_lpss, {4096}},
    {0x0a9, 0x8086, 0x54e9, Kind::sleeping_lpss, {4096}},
    {0x0e0, 0x8086, 0x54ba, Kind::bridge, {}},
    {0x0e6, 0x8086, 0x54be, Kind::bridge, {}},
    {0x0e8, 0x8086, 0x54b0, Kind::bridge, {}},
    {0x0f0, 0x8086, 0x54a8, Kind::sleeping_lpss, {4096}},
    {0x0f3, 0x8086, 0x54ab, Kind::sleeping_lpss, {4096}},
    {0x0f8, 0x8086, 0x5481, Kind::espi, {}},
    {0x0fb, 0x8086, 0x54c8, Kind::inactive, {16384, 0, 0, 0, 1u << 20, 0}},
    {0x0fc, 0x8086, 0x54a3, Kind::inactive, {256, 0, 0, 0, 32, 0}},
    {0x0fd, 0x8086, 0x54a4, Kind::inactive, {4096}},
    {0x100, 0x10ec, 0x8168, Kind::nic, {256, 0, 4096, 0, 16384, 0}},
    {0x200, 0x1987, 0x5015, Kind::nvme, {16384}},
    {0x300, 0x1fe9, 0x0100, Kind::inactive, {256u << 20, 1u << 20}}};

inline const Device* profile(const pci::Function& f) {
    const auto rid = (uint16_t(f.address.bus) << 8) | (f.address.device << 3) | f.address.function;
    if (f.address.segment || f.ambiguous_capabilities)
        return nullptr;
    for (const auto& d : devices)
        if (d.requester == rid && d.vendor == f.vendor && d.product == f.device_id &&
            (f.header & 0x7f) == (d.kind == Kind::bridge ? 1 : 0))
            return &d;
    return nullptr;
}

/** Exact NVMe path with no other downstream requester sharing its forwarding gate. */
inline bool device_upstream(const pci::Inventory& inventory, size_t index, Kind kind,
                            size_t& parent) {
    if (inventory.count > pci::Inventory::capacity || index >= inventory.count)
        return false;
    const auto& f = inventory.functions[index];
    const auto* d = profile(f);
    if (!d || d->kind != kind || (kind != Kind::nvme && kind != Kind::nic) || f.parent >= index)
        return false;
    const auto& bridge = inventory.functions[f.parent];
    const auto* b = profile(bridge);
    if (!b || b->kind != Kind::bridge || bridge.parent != UINT16_MAX ||
        !bridge.capabilities[pci::pcie] || bridge.secondary != f.address.bus ||
        bridge.subordinate != f.address.bus)
        return false;
    for (size_t i = 0; i < inventory.count; ++i)
        if (i != index && inventory.functions[i].parent == f.parent)
            return false;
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

// An unassigned aperture is not a zero-based resource. Only the reviewed LPSS
// functions may retain it, with D3hot and both decoding enables still clear.
inline bool sleeping_unassigned_bar(const pci::Function& f, uint32_t command, uint32_t power,
                                    uint64_t base) {
    const auto* d = profile(f);
    return d && d->kind == Kind::sleeping_lpss && !base && !(command & 3) && power != 0xffff &&
           (power & 3) == 3;
}

// Preserve the complete discovered command word, including firmware SERR
// policy. Only the low decoding/master bits have a fixed board requirement.
inline bool configuration_host_master(const pci::Function& f, uint32_t command) {
    const auto* d = profile(f);
    return d && d->kind == Kind::host && (f.class_revision >> 8) == 0x060000 &&
           (command & 7) == 6 && command == f.command;
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/dmar_handoff.hpp>
#include "../kernel/firmware/pci_inventory.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace kernel;

int main() {
    pci::Inventory inventory{};

    // Captured placement is fixture input only. A standard controller's
    // class selects its retirement protocol even when its vendor changes.
    struct Sample {
        unsigned rid, vendor, product, class_code;
    };

    constexpr Sample samples[] = {
        {0x000, 0x8086, 0x461c, 0x060000}, {0x010, 0x8086, 0x46d1, 0x030000},
        {0x068, 0x8086, 0x464e, 0x0c0330}, {0x0a0, 0x8086, 0x54ed, 0x0c0330},
        {0x0a2, 0x8086, 0x54ef, 0},        {0x0a3, 0x8086, 0x54f0, 0},
        {0x0a8, 0x8086, 0x54e8, 0},        {0x0a9, 0x8086, 0x54e9, 0},
        {0x0e0, 0x8086, 0x54ba, 0x060400}, {0x0e6, 0x8086, 0x54be, 0x060400},
        {0x0e8, 0x8086, 0x54b0, 0x060400}, {0x0f0, 0x8086, 0x54a8, 0},
        {0x0f3, 0x8086, 0x54ab, 0},        {0x0f8, 0x8086, 0x5481, 0x060100},
        {0x0fb, 0x8086, 0x54c8, 0},        {0x0fc, 0x8086, 0x54a3, 0},
        {0x0fd, 0x8086, 0x54a4, 0},        {0x100, 0x10ec, 0x8168, 0x020000},
        {0x200, 0x1987, 0x5015, 0x010802}, {0x300, 0x1fe9, 0x0100, 0}};
    assert(inventory.functions.ensure(sizeof(samples) / sizeof(*samples) + 1));
    for (const auto& d : samples) {
        auto& f = inventory.functions[inventory.count++];
        f.address = {0, uint8_t(d.rid >> 8), uint8_t((d.rid >> 3) & 31), uint8_t(d.rid & 7)};
        f.vendor = d.vendor;
        f.device_id = d.product;
        f.header = d.class_code == 0x060400;
        if (f.header)
            f.capabilities[pci::pcie] = 0x40;
        f.parent = SIZE_MAX;
        f.class_revision = (d.class_code << 8) | (d.product == 0x8168 ? 0x15 : 0);
        if (d.class_code == 0x060000)
            f.command = 6;
    }
    assert(iommu::dmar::matches_inventory(inventory));
    for (size_t i = 0; i < inventory.count; ++i) {
        auto saved = inventory.functions[i];
        inventory.functions[i].device_id = 0xbeef;
        if (samples[i].class_code == 0x010802 || samples[i].class_code == 0x0c0330)
            assert(iommu::dmar::matches_inventory(inventory));
        if (i == 0 || i == 1)
            assert(!iommu::dmar::matches_inventory(inventory));
        inventory.functions[i].header = 2;
        assert(!iommu::dmar::matches_inventory(inventory));
        inventory.functions[i] = saved;
        inventory.functions[i].ambiguous_capabilities = 1;
        assert(!iommu::dmar::matches_inventory(inventory));
        inventory.functions[i] = saved;
        inventory.functions[i].address.segment = 1;
        assert(iommu::dmar::matches_inventory(inventory));
        inventory.functions[i] = saved;
    }
    auto host = inventory.functions[0];
    host.class_revision = 0x06000000;
    host.command = 0x106;
    assert(iommu::dmar::configuration_host_master(host, 0x106));
    assert(!iommu::dmar::configuration_host_master(host, 6)); // Configuration drift.
    host.command = 7;
    assert(!iommu::dmar::configuration_host_master(host, 7));
    host.command = 6;
    assert(iommu::dmar::configuration_host_master(host, 6));
    host.class_revision = 0x03000000;
    assert(!iommu::dmar::configuration_host_master(host, 6));
    auto lpss = inventory.functions[6];
    assert(iommu::dmar::sleeping_unassigned_bar(lpss, 4, 11, 0));
    for (auto command : {2u, 3u, 6u})
        assert(!iommu::dmar::sleeping_unassigned_bar(lpss, command, 11, 0));
    for (auto power : {0u, 1u, 2u, 0xffffu})
        assert(!iommu::dmar::sleeping_unassigned_bar(lpss, 4, power, 0));
    assert(!iommu::dmar::sleeping_unassigned_bar(lpss, 4, 11, 4096));
    assert(!iommu::dmar::sleeping_unassigned_bar(inventory.functions[1], 4, 11, 0));
    lpss.bars[0] = 4;
    assert(iommu::dmar::sleeping_unassigned_bar(lpss, 4, 11, 0));
    lpss.bars[1] = 1;
    assert(!iommu::dmar::sleeping_unassigned_bar(lpss, 4, 11, 0));
    uint16_t acs_controls = 0;
    assert(iommu::dmar::nic_acs_control(0x1f, acs_controls) && acs_controls == 0x1f);
    assert(iommu::dmar::nic_acs_control(0x001d001f, acs_controls) && acs_controls == 0x1f);
    for (unsigned acs : {0u, 0x001d001du, 0x0040001fu, UINT32_MAX}) {
        acs_controls = 0x55aa;
        assert(!iommu::dmar::nic_acs_control(acs, acs_controls) && acs_controls == 0x55aa);
    }
    auto rtl = inventory.functions[17];
    rtl.class_revision = 0x02000015;
    uint16_t decoded = 0xffff;
    assert(iommu::dmar::nic_decode_command(rtl, 0, 8, decoded) && decoded == 2);
    assert(iommu::dmar::nic_decode_command(rtl, 6, 8, decoded) && decoded == 6);
    for (unsigned command : {4u, 0xffffu, 0x10000u}) {
        decoded = 0x55aa;
        assert(!iommu::dmar::nic_decode_command(rtl, command, 8, decoded) && decoded == 0x55aa);
    }
    for (unsigned power : {1u, 2u, 3u, 0xffffu})
        assert(!iommu::dmar::nic_decode_command(rtl, 0, power, decoded));
    assert(!iommu::dmar::nic_decode_command(host, 0, 8, decoded));
    // Root-port forwarding is enabled only for the retained, single-child path.
    for (auto& f : inventory.functions)
        f.parent = SIZE_MAX;
    auto& nvme = inventory.functions[18];
    auto& bridge = inventory.functions[9];
    nvme.parent = 9;
    bridge.capabilities[pci::pcie] = 0x40;
    bridge.secondary = bridge.subordinate = 2;
    size_t parent = 99;
    assert(iommu::dmar::nvme_upstream(inventory, 18, parent) && parent == 9);
    nvme.address.segment = 1;
    assert(!iommu::dmar::nvme_upstream(inventory, 18, parent));
    bridge.address.segment = 1;
    assert(iommu::dmar::nvme_upstream(inventory, 18, parent));
    nvme.address.segment = bridge.address.segment = 0;
    inventory.functions[19].parent = 9;
    assert(!iommu::dmar::nvme_upstream(inventory, 18, parent));
    inventory.functions[19].parent = SIZE_MAX;
    bridge.subordinate = 1;
    assert(!iommu::dmar::nvme_upstream(inventory, 18, parent));
    bridge.subordinate = 2;
    nvme.parent = 18;
    assert(!iommu::dmar::nvme_upstream(inventory, 18, parent));
    // A PCIe switch adds an ancestor and may reserve spare bus numbers.
    nvme.parent = 9;
    auto& upstream = inventory.functions[8];
    bridge.parent = 8;
    bridge.address.bus = upstream.secondary = 1;
    upstream.subordinate = 7;
    assert(iommu::dmar::nvme_upstream(inventory, 18, parent) && parent == 9);
    inventory.functions[19].parent = 8;
    assert(!iommu::dmar::nvme_upstream(inventory, 18, parent));
    inventory.functions[19].parent = bridge.parent = SIZE_MAX;
    bridge.address.bus = 0;
    nvme.parent = SIZE_MAX;
    // The Realtek path has the same sole-child constraint, but cannot borrow
    // the NVMe root port or accept a foreign endpoint behind that port.
    auto& nic = inventory.functions[17];
    auto& nic_bridge = inventory.functions[8];
    nic.parent = 8;
    nic_bridge.capabilities[pci::pcie] = 0x40;
    nic_bridge.secondary = nic_bridge.subordinate = 1;
    assert(iommu::dmar::nic_upstream(inventory, 17, parent) && parent == 8);
    assert(!iommu::dmar::nvme_upstream(inventory, 17, parent));
    inventory.functions[19].parent = 8;
    assert(!iommu::dmar::nic_upstream(inventory, 17, parent));
    inventory.functions[19].parent = SIZE_MAX;
    nic_bridge.capabilities[pci::pcie] = 0;
    assert(!iommu::dmar::nic_upstream(inventory, 17, parent));
    nic_bridge.capabilities[pci::pcie] = 0x40;
    nic.parent = SIZE_MAX;
    --inventory.count;
    assert(iommu::dmar::matches_inventory(inventory));
    ++inventory.count;
    inventory.functions[18].address.bus = 0x37;
    assert(iommu::dmar::matches_inventory(inventory));
    inventory.functions[inventory.count] = inventory.functions[18];
    inventory.functions[inventory.count++].address.device = 3;
    assert(iommu::dmar::matches_inventory(inventory));
    inventory.functions[1] = inventory.functions[0];
    assert(!iommu::dmar::matches_inventory(inventory));
    puts(
        "PASS: VT-d device inventory accepts relocated and repeated devices; rejects ambiguous identities");
}

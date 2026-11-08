#include <kernel/platform/azw_n100.hpp>
#include "../kernel/platform/azw_n100/profile.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace kernel;

int main() {
    pci::Inventory inventory{};
    for (const auto& d : platform::azw_n100::devices) {
        auto& f = inventory.functions[inventory.count++];
        f.address = {0, uint8_t(d.requester >> 8), uint8_t((d.requester >> 3) & 31),
                     uint8_t(d.requester & 7)};
        f.vendor = d.vendor;
        f.device_id = d.product;
        f.header = d.kind == platform::azw_n100::Kind::bridge ? 1 : 0;
    }
    assert(platform::azw_n100::matches_inventory(inventory));
    for (size_t i = 0; i < inventory.count; ++i) {
        auto saved = inventory.functions[i];
        ++inventory.functions[i].device_id;
        assert(!platform::azw_n100::matches_inventory(inventory));
        inventory.functions[i] = saved;
        inventory.functions[i].ambiguous_capabilities = 1;
        assert(!platform::azw_n100::matches_inventory(inventory));
        inventory.functions[i] = saved;
        inventory.functions[i].address.segment = 1;
        assert(!platform::azw_n100::matches_inventory(inventory));
        inventory.functions[i] = saved;
    }
    auto host = inventory.functions[0];
    host.class_revision = 0x06000000;
    host.command = 0x106;
    assert(platform::azw_n100::configuration_host_master(host, 0x106));
    assert(!platform::azw_n100::configuration_host_master(host, 6)); // Configuration drift.
    host.command = 7;
    assert(!platform::azw_n100::configuration_host_master(host, 7));
    host.command = 6;
    assert(platform::azw_n100::configuration_host_master(host, 6));
    host.class_revision = 0x03000000;
    assert(!platform::azw_n100::configuration_host_master(host, 6));
    auto lpss = inventory.functions[6];
    assert(platform::azw_n100::sleeping_unassigned_bar(lpss, 4, 11, 0));
    for (auto command : {2u, 3u, 6u})
        assert(!platform::azw_n100::sleeping_unassigned_bar(lpss, command, 11, 0));
    for (auto power : {0u, 1u, 2u, 0xffffu})
        assert(!platform::azw_n100::sleeping_unassigned_bar(lpss, 4, power, 0));
    assert(!platform::azw_n100::sleeping_unassigned_bar(lpss, 4, 11, 4096));
    assert(!platform::azw_n100::sleeping_unassigned_bar(inventory.functions[1], 4, 11, 0));
    uint16_t acs_controls = 0;
    assert(platform::azw_n100::nic_acs_control(0x1f, acs_controls) && acs_controls == 0x1f);
    assert(platform::azw_n100::nic_acs_control(0x001d001f, acs_controls) && acs_controls == 0x1f);
    for (unsigned acs : {0u, 0x001d001du, 0x0040001fu, UINT32_MAX}) {
        acs_controls = 0x55aa;
        assert(!platform::azw_n100::nic_acs_control(acs, acs_controls) && acs_controls == 0x55aa);
    }
    auto rtl = inventory.functions[17];
    rtl.class_revision = 0x02000015;
    uint16_t decoded = 0xffff;
    assert(platform::azw_n100::nic_decode_command(rtl, 0, 8, decoded) && decoded == 2);
    assert(platform::azw_n100::nic_decode_command(rtl, 6, 8, decoded) && decoded == 6);
    for (unsigned command : {4u, 0xffffu, 0x10000u}) {
        decoded = 0x55aa;
        assert(!platform::azw_n100::nic_decode_command(rtl, command, 8, decoded) &&
               decoded == 0x55aa);
    }
    for (unsigned power : {1u, 2u, 3u, 0xffffu})
        assert(!platform::azw_n100::nic_decode_command(rtl, 0, power, decoded));
    assert(!platform::azw_n100::nic_decode_command(host, 0, 8, decoded));
    // Root-port forwarding is enabled only for the retained, single-child path.
    for (auto& f : inventory.functions)
        f.parent = UINT16_MAX;
    auto& nvme = inventory.functions[18];
    auto& bridge = inventory.functions[9];
    nvme.parent = 9;
    bridge.capabilities[pci::pcie] = 0x40;
    bridge.secondary = bridge.subordinate = 2;
    size_t parent = 99;
    assert(platform::azw_n100::nvme_upstream(inventory, 18, parent) && parent == 9);
    inventory.functions[19].parent = 9;
    assert(!platform::azw_n100::nvme_upstream(inventory, 18, parent));
    inventory.functions[19].parent = UINT16_MAX;
    bridge.subordinate = 3;
    assert(!platform::azw_n100::nvme_upstream(inventory, 18, parent));
    bridge.subordinate = 2;
    nvme.parent = 18;
    assert(!platform::azw_n100::nvme_upstream(inventory, 18, parent));
    nvme.parent = UINT16_MAX;
    // The Realtek path has the same sole-child constraint, but cannot borrow
    // the NVMe root port or accept a foreign endpoint behind that port.
    auto& nic = inventory.functions[17];
    auto& nic_bridge = inventory.functions[8];
    nic.parent = 8;
    nic_bridge.capabilities[pci::pcie] = 0x40;
    nic_bridge.secondary = nic_bridge.subordinate = 1;
    assert(platform::azw_n100::nic_upstream(inventory, 17, parent) && parent == 8);
    assert(!platform::azw_n100::nvme_upstream(inventory, 17, parent));
    inventory.functions[19].parent = 8;
    assert(!platform::azw_n100::nic_upstream(inventory, 17, parent));
    inventory.functions[19].parent = UINT16_MAX;
    nic_bridge.capabilities[pci::pcie] = 0;
    assert(!platform::azw_n100::nic_upstream(inventory, 17, parent));
    nic.parent = UINT16_MAX;
    --inventory.count;
    assert(!platform::azw_n100::matches_inventory(inventory));
    ++inventory.count;
    inventory.functions[1] = inventory.functions[0];
    assert(!platform::azw_n100::matches_inventory(inventory));
    puts(
        "PASS: exact N100 board inventory, missing/changed/duplicate/ambiguous/foreign-segment refusal");
}

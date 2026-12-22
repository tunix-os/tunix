// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_catalog.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel::pci;

namespace {
Discovery discovery;
Catalog catalog;
uint16_t controls = 0x1f;
bool reads = true;
uint32_t bus_routes = 0x020100;

bool read(void*, Address a, uint16_t offset, unsigned, uint32_t& value) {
    if (!reads)
        return false;
    value = 0;
    if (offset == 0x0e)
        value = a.bus == 0 ? 1 : 0;
    if (offset == 0x18)
        value = bus_routes;
    if (offset == 0x42)
        value = (a.bus == 0 ? 4 : 0) << 4;
    if (offset == 0x44)
        value = 1u << 28;
    if (offset == 0x52)
        value = 0x84;
    if (offset == 0x104)
        value = 0x1f | (uint32_t(controls) << 16);
    return true;
}

void setup() {
    discovery = {};
    assert(discovery.roots.ensure(1));
    discovery.state = DiscoveryState::complete;
    discovery.count = 1;
    discovery.roots[0] = {{0, 0, 8}, DiscoveryState::complete, {}, {}, 0, 0, 5, 2};
    assert(discovery.inventory.functions.ensure(5));
    discovery.inventory.count = 5;
    for (unsigned i = 0; i < 5; ++i) {
        auto& f = discovery.inventory.functions[i];
        f.address = {0, uint8_t(i ? 1 : 0), uint8_t(i < 3 ? 0 : i - 2), uint8_t(i == 2)};
        f.parent = i ? 0 : SIZE_MAX;
        f.capabilities[pcie] = 0x40;
    }
    auto& bridge = discovery.inventory.functions[0];
    bridge.header = 1;
    bridge.secondary = 1;
    bridge.subordinate = 2;
    bridge.capabilities[acs] = 0x100;
}
}

int main() {
    setup();
    Config config{nullptr, read, 4096};
    assert(build_catalog(discovery, config, 7, catalog));
    assert(catalog.count == 5 && catalog.groups == 4);
    assert(catalog.records[1].group == catalog.records[2].group);
    assert(catalog.records[1].group != catalog.records[0].group);
    assert(catalog.records[1].flr_advertised && catalog.records[1].reset_bridge == 0);
    assert(reset_affects(discovery.inventory, 0, 4));
    assert(!reset_affects(discovery.inventory, 0, 0));
    assert(catalog.lookup(7, 5) && !catalog.lookup(8, 5) && !catalog.lookup(7, 0));
    assert(catalog.records[1].obligations & service_policy);
    assert(verify_catalog_path(catalog, discovery.inventory, config, 7, 2));
    assert(!verify_catalog_path(catalog, discovery.inventory, config, 8, 2));
    bus_routes = 0x030100;
    assert(!verify_catalog_path(catalog, discovery.inventory, config, 7, 2));
    bus_routes = 0x020100;
    discovery.inventory.functions[1].vendor = 0xabcd;
    assert(!verify_catalog_path(catalog, discovery.inventory, config, 7, 2));
    discovery.inventory.functions[1].vendor = 0;
    assert(verify_catalog_path(catalog, discovery.inventory, config, 7, 2));
    controls = 0;
    assert(!verify_catalog_path(catalog, discovery.inventory, config, 7, 2));
    assert(build_catalog(discovery, config, 8, catalog) && catalog.groups == 1);
    controls = 0x5f; // Direct-translated forwarding disqualifies this boundary.
    assert(build_catalog(discovery, config, 9, catalog) && catalog.groups == 1);
    controls = 0x1f;
    discovery.state = DiscoveryState::partial;
    discovery.inventory.functions[1].capabilities[ats] = 0x180;
    assert(build_catalog(discovery, config, 10, catalog));
    assert(catalog.records[1].obligations & incomplete_inventory);
    assert(catalog.records[1].obligations & unsupported_extension);
    discovery.inventory.functions[1].parent = 1;
    assert(!build_catalog(discovery, config, 11, catalog) && !catalog.epoch && !catalog.count);
    setup();
    reads = false;
    assert(!build_catalog(discovery, config, 12, catalog) && !catalog.count);
    std::puts("PASS: catalog epochs, ACS controls, grouping, reset scopes and refusal");
}

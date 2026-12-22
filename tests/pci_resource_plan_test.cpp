// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_resource_plan.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel;
using namespace kernel::pci;
using namespace kernel::device;

static bool read(void*, Address a, uint16_t offset, unsigned, uint32_t& value) {
    switch (offset) {
    case 0x20:
        value = 0xfff0;
        break; // Disabled non-prefetchable window.
    case 0x24:
        value = a.bus == 32 ? 0x01f10101 : 0x01f10181;
        break;
    case 0x28:
    case 0x2c:
        value = 2;
        break;
    case 0x1c:
        value = 0xf0;
        break; // Disabled I/O window.
    case 0x30:
        value = 0;
        break;
    default:
        return false;
    }
    return true;
}

// Model optional windows that read zero, with no matching parent aperture.
static bool zero_windows(void*, Address a, uint16_t at, unsigned, uint32_t& value) {
    if (at == 0x24 || at == 0x1c) {
        value = 0;
        return true;
    }
    if (at == 0x20) {
        value = a.bus == 32 ? 0x91f09000 : 0x90f09000;
        return true;
    }
    // Narrow windows do not implement any upper registers.
    return false;
}

int main() {
    static acpi::NamespaceRoots roots;
    assert(roots.roots.ensure(2));
    roots.count = 2;
    for (size_t i = 0; i < 2; ++i) {
        auto& r = roots.roots[i];
        r.segment = i ? 9 : 7;
        r.first_bus = 32;
        r.last_bus = 40;
        assert(r.windows.ensure(2));
        r.window_count = 2;
        r.windows[0] = {{32, 41}, acpi::ResourceSpace::bus, 0, 0, 0, true};
        r.windows[1] = {i ? Range{0x90000000, 0xa0000000} : Range{0x200000000, 0x204000000},
                        acpi::ResourceSpace::memory,
                        1,
                        0,
                        0,
                        true};
    }
    static Inventory inventory;
    assert(inventory.functions.ensure(4));
    inventory.count = 4;
    for (size_t i = 0; i < 4; ++i) {
        auto& f = inventory.functions[i];
        f.address = {uint16_t(i == 3 ? 9 : 7), uint8_t(i == 3 ? 32 : 32 + i), 0, 0};
        f.parent = i == 0 || i == 3 ? SIZE_MAX : i - 1;
        if (i < 2) {
            f.header = 1;
            f.secondary = 33 + i;
            f.subordinate = 34;
        }
    }
    Config config{nullptr, read, 4096};
    const Resource excluded[]{
        {{SpaceKind::memory, 0}, {0x2017ff000, 0x201801000}, 1, ClaimKind::exclusive}};
    static ResourcePlan plan;
    assert(plan.initialize(roots, inventory, config, excluded, 1));
    assert(plan.ready());
    ResourceToken token;
    // Exclusion straddles a nested bridge boundary; both halves stay reserved.
    assert(!plan.claim_device(1, SpaceKind::memory, {0x2017ff000, 0x201800000}, 2, token));
    assert(!plan.claim_device(2, SpaceKind::memory, {0x201800000, 0x201801000}, 3, token));
    assert(plan.claim_device(2, SpaceKind::memory, {0x201802000, 0x201803000}, 4, token));
    assert(!plan.claim_device(2, SpaceKind::memory, {0x201802000, 0x201803000}, 5, token));
    assert(plan.claim_device(2, SpaceKind::memory, {0x201803000, 0x201804000}, 4, token));
    assert(plan.owns_memory(4, {0x201802000, 0x201804000}));
    assert(!plan.owns_memory(5, {0x201802000, 0x201804000}));
    assert(!plan.owns_memory(4, {0x201802000, 0x201805000}));
    // Top-level function may not borrow another firmware root's aperture.
    assert(!plan.claim_device(3, SpaceKind::memory, {0x200002000, 0x200003000}, 6, token));
    assert(plan.claim_device(3, SpaceKind::memory, {0x90002000, 0x90003000}, 6, token));
    assert(!plan.claim_device(4, SpaceKind::memory, {0x90004000, 0x90005000}, 7, token));
    assert(!plan.initialize(roots, inventory, config, nullptr, 0));
    static ResourcePlan zeros;
    roots.roots[0].windows[1].range = {0x90000000, 0x92000000};
    roots.roots[1].windows[1].range = {0x200000000, 0x204000000};
    assert(zeros.initialize(roots, inventory, {nullptr, zero_windows, 4096}, nullptr, 0));
    assert(zeros.claim_device(2, SpaceKind::memory, {0x90100000, 0x90108000}, 4, token));
    assert(!zeros.claim_device(2, SpaceKind::memory, {0, 4096}, 4, token));
    assert(!zeros.claim_device(2, SpaceKind::io, {0x80, 0x81}, 4, token));
    assert(zeros.conflicts({SpaceKind::memory, 0}, {0, 4096}, SIZE_MAX));
    assert(zeros.conflicts({SpaceKind::io, 0}, {0x80, 0x81}, SIZE_MAX));
    roots.roots[0].windows[1].range = {0x200000000, 0x204000000};
    static ResourcePlan bad;
    roots.roots[1].windows[1].range = {0x200000000, 0x204000000};
    assert(!bad.initialize(roots, inventory, config, nullptr, 0));
    assert(!bad.ready() && bad.count());
    assert(!bad.claim_device(0, SpaceKind::memory, {0x200001000, 0x200002000}, 8, token));
    std::puts(
        "PASS: firmware roots, nested 64-bit bridge windows, split exclusions and retained failure");
}

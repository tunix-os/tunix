// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_resources.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/acpi_event_budget.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel::device;

int main() {
    kernel::acpi::EventBudget budget;
    assert(budget.accept(100, 10, 2));
    assert(budget.accept(105, 10, 2));
    assert(!budget.accept(109, 10, 2));
    assert(budget.accept(110, 10, 2));
    assert(!budget.accept(109, 10, 2));
    assert(!budget.accept(111, 0, 2));
    assert(!budget.accept(111, 10, 0));

    struct Fixture : OwnershipLedger {
        bool reserve(Space space, Range range, uint64_t owner) {
            return prepare(count()) && OwnershipLedger::reserve(space, range, owner);
        }
    };

    Fixture bus_ownership;
    assert(bus_ownership.reserve({SpaceKind::bus, 1}, {1, 16}, 10));
    assert(!bus_ownership.reserve({SpaceKind::bus, 1}, {15, 20}, 11));
    assert(bus_ownership.reserve({SpaceKind::bus, 2}, {1, 16}, 11));
    assert(!bus_ownership.reserve({SpaceKind::bus, 1}, {255, 257}, 10));
    Fixture ownership;
    const Space mem{SpaceKind::memory, 0}, cfg{SpaceKind::configuration, 3};
    assert(ownership.reserve(mem, {0x1000, 0x2000}, 0));
    assert(ownership.reserve(mem, {0x1800, 0x1900}, 0) && ownership.count() == 1);
    assert(!ownership.reserve(mem, {0x1800, 0x2800}, 7));
    assert(ownership.reserve(mem, {0x2000, 0x3000}, 7));
    assert(!ownership.reserve(mem, {0x1800, 0x2800}, 0));
    assert(ownership.count() == 2);
    assert(!ownership.reserve(mem, {0x1000, 0x1100}, 8));
    assert(ownership.reserve(cfg, {256, 257}, 0));
    assert(!ownership.reserve(cfg, {256, 257}, 7));
    assert(ownership.reserve({SpaceKind::configuration, 4}, {256, 257}, 7));
    assert(!ownership.reserve({SpaceKind::io, 0}, {65535, 65537}, 0));
    assert(!ownership.reserve({SpaceKind(99), 0}, {0, 1}, 0));
    assert(!ownership.reserve(mem, {5, 5}, 0));
    bool transferred;
    assert(ownership.take_configuration(3, 256, 7, transferred) && transferred);
    assert(!ownership.owns(cfg, {256, 257}, 0));
    assert(!ownership.reserve(cfg, {256, 257}, 0));
    assert(!ownership.take_configuration(3, 256, 8, transferred));
    assert(ownership.reserve(cfg, {258, 260}, 0));
    assert(!ownership.take_configuration(3, 259, 7, transferred));
    assert(ownership.owns(cfg, {258, 260}, 0));
    Resource copied[2];
    size_t copied_count;
    assert(ownership.firmware_resources(copied, 2, copied_count) && copied_count == 1);
    assert(copied[0].space == mem && copied[0].range.begin == 0x1000);
    assert(!ownership.firmware_resources(nullptr, 0, copied_count) && copied_count == 0);
    for (size_t i = ownership.count(); i < 2049; ++i) {
        assert(ownership.reserve(mem, {0x10000 + 2 * i, 0x10001 + 2 * i}, 0));
    }
    assert(ownership.reserve(mem, {0x8000, 0x8001}, 0));
    assert(ownership.reserve(mem, {0x1800, 0x1900}, 0));

    ResourceRegistry registry;
    ResourceNode root, bridge, bar, other, reused;
    ResourceToken r, b, leaf, temporary;
    Resource memory{{SpaceKind::memory, 0}, {0x80000000, 0xf0000000}, 1, ClaimKind::window};
    assert(registry.claim(root, memory, {}, r) == ClaimError::none);
    auto request = memory;
    request.range = {0x90000000, 0xa0000000};
    assert(registry.claim(bridge, request, r, b) == ClaimError::none);
    request.range = {0x90000000, 0x90100000};
    request.kind = ClaimKind::exclusive;
    request.owner = 2;
    assert(registry.claim(bar, request, b, leaf) == ClaimError::none);
    assert(registry.release(r) == ClaimError::busy && registry.release(b) == ClaimError::busy);
    assert(registry.claim(other, request, b, temporary) == ClaimError::conflict);
    assert(!temporary.node && !temporary.generation);
    assert(registry.claim(other, request, r, temporary) == ClaimError::conflict);
    assert(registry.claim(other, request, {}, temporary) == ClaimError::conflict);
    assert(registry.claim(other, request, leaf, temporary) == ClaimError::conflict);
    Range gap;
    assert(registry.find_gap(b, 0x1000, 0x2000, 0xa0000000, gap));
    assert(gap.begin == 0x90100000 && gap.end == 0x90101000);
    assert(!registry.find_gap(b, 0x1000, 0x2000, 0x90100000, gap));
    assert(!registry.find_gap(b, 0x1000, 3, UINT64_MAX, gap));
    assert(!registry.find_gap(leaf, 1, 1, UINT64_MAX, gap));
    assert(registry.check(request, b) == ClaimError::conflict && registry.count() == 3);
    assert(registry.find_gap(r, 0x1000, 0x1000, UINT64_MAX, gap));
    assert(gap.begin == 0x80000000); // Child windows themselves consume parent space.
    Resource snapshot;
    assert(registry.inspect(leaf, snapshot) && snapshot.owner == 2);
    assert(registry.release(leaf) == ClaimError::none);
    assert(!registry.inspect(leaf, snapshot));
    assert(registry.claim(bar, request, b, temporary) == ClaimError::none);
    assert(temporary.generation != leaf.generation);
    assert(registry.release(leaf) == ClaimError::stale);
    assert(registry.release(temporary) == ClaimError::none);
    request.range = {0x8fffffff, 0x90000001};
    assert(registry.claim(other, request, b, temporary) == ClaimError::conflict);
    request.range = {0x90100000, 0x90200000};
    assert(registry.claim(other, request, b, temporary) == ClaimError::none);
    assert(registry.release(temporary) == ClaimError::none);
    assert(registry.release(b) == ClaimError::none);
    assert(registry.release(r) == ClaimError::none);
    assert(registry.count() == 0);
    assert(registry.claim(reused, request, r, temporary) == ClaimError::stale);
    request.space = {SpaceKind::bus, 7};
    request.range = {0, 256};
    assert(registry.claim(root, request, {}, r) == ClaimError::none);
    request.space.segment = 8;
    assert(registry.claim(other, request, {}, b) == ClaimError::none);
    request.space.segment = 7;
    assert(registry.claim(bridge, request, {}, temporary) == ClaimError::conflict);
    assert(registry.release(b) == ClaimError::none && registry.release(r) == ClaimError::none);
    request.space = {SpaceKind::io, 0};
    request.range = {65535, 65537};
    assert(registry.claim(root, request, {}, r) == ClaimError::invalid);
    request.range = {65535, 65536};
    assert(registry.claim(root, request, {}, r) == ClaimError::none);
    ResourceRegistry alien;
    assert(alien.release(r) == ClaimError::stale);
    assert(registry.release(r) == ClaimError::none);
    request.space.segment = 1;
    assert(registry.claim(root, request, {}, r) == ClaimError::invalid);
    request.space.segment = 0;
    request.range.end = request.range.begin;
    assert(registry.claim(root, request, {}, r) == ClaimError::invalid);
    assert(registry.count() == 0);
    std::puts("PASS: hierarchical resource claims, conflicts, namespaces and stale generations");
}

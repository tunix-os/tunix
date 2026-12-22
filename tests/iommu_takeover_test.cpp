// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <initializer_list>
#include <kernel/iommu_takeover.hpp>
#include <kernel/amd_iommu_control.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel;

namespace {
acpi::IoFirmware firmware;
pci::Discovery discovery;
pci::Catalog catalog;
uint16_t commands[4];
unsigned visited, platforms;
size_t reject;
bool restart;

void put(uint8_t* p, uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        p[i] = value >> (i * 8);
}

bool read(void*, pci::Address a, uint16_t offset, unsigned, uint32_t& value) {
    for (size_t i = 0; i < discovery.inventory.count; ++i) {
        const auto& f = discovery.inventory.functions[i];
        if (!(f.address == a))
            continue;
        if (offset == 0)
            value = (uint32_t(f.device_id) << 16) | f.vendor;
        else if (offset == 4)
            value = commands[i];
        else
            return false;
        return true;
    }
    return false;
}

pci::Config config{nullptr, read, 4096};

bool platform(void*, const iommu::Scope&) {
    ++platforms;
    return true;
}

bool function(void*, size_t i, const pci::Function&, const iommu::Scope&) {
    assert(platforms);
    visited |= 1u << i;
    if (i == reject)
        return false;
    commands[i] &= ~4u;
    if (restart && i == 1)
        commands[0] |= 4;
    return true;
}

iommu::TakeoverProvider provider{nullptr, platform, function};

void reset() {
    firmware.reset();
    for (auto* table : {&firmware.dmar, &firmware.ivrs}) {
        table->bytes = static_cast<uint8_t*>(memory::allocate_zeroed(1, 512));
        table->records = static_cast<acpi::IoTable::Record*>(
            memory::allocate_zeroed(8, sizeof(acpi::IoTable::Record)));
        assert(table->bytes && table->records);
    }
    discovery = {};
    assert(discovery.roots.ensure(1));
    catalog = {};
    visited = platforms = 0;
    reject = SIZE_MAX;
    restart = false;
    discovery.state = pci::DiscoveryState::complete;
    assert(discovery.inventory.functions.ensure(4) && catalog.records.ensure(4));
    discovery.inventory.count = catalog.count = 4;
    catalog.epoch = 8;
    catalog.groups = 2;
    for (size_t i = 0; i < 4; ++i) {
        auto& f = discovery.inventory.functions[i];
        f.address = {uint16_t(i < 2 ? 7 : 9), uint8_t(i == 1 ? 33 : 32), uint8_t(i), 0};
        f.vendor = 0xabcd;
        f.device_id = i;
        f.parent = i == 1 ? 0 : SIZE_MAX;
        catalog.records[i].address = f.address;
        catalog.records[i].group = i < 2 ? 1 : 2;
        catalog.records[i].requester = i == 1 ? 0x2000 : 0x2000 + i * 8;
        commands[i] = 7;
    }
    auto& bridge = discovery.inventory.functions[0];
    bridge.header = 1;
    bridge.secondary = bridge.subordinate = 33;
    auto& table = firmware.dmar;
    table.understood = true;
    table.length = 80;
    table.count = 2;
    for (unsigned i = 0; i < 2; ++i) {
        table.records[i] = {uint16_t(48 + 16 * i), 16, 0};
        auto* p = table.bytes + 48 + 16 * i;
        p[4] = 1; // Include-all, independently per segment.
        put(p + 6, i ? 9 : 7, 2);
        put(p + 8, i ? 0x91000000 : 0x90000000, 8);
    }
}
}

int main() {
    assert(iommu::amd_cold_engine(0, 0, 0));
    constexpr uint64_t features = (1ull << 44) | (1ull << 50);
    constexpr uint64_t f34_control = 0x220000000400ull;
    assert(iommu::amd_cold_engine(f34_control, 0, features));
    assert(!iommu::amd_cold_engine(f34_control | 1, 0, features));
    assert(!iommu::amd_cold_engine(f34_control, 0, 1ull << 44));
    assert(!iommu::amd_cold_engine(f34_control, 0, 1ull << 50));
    assert(!iommu::amd_cold_engine(f34_control, 0, UINT64_MAX));
    for (unsigned bit = 0; bit < 64; ++bit) {
        assert(!iommu::amd_cold_engine(f34_control, 1ull << bit, features));
        assert(iommu::amd_cold_engine(1ull << bit, 0, features) ==
               (bit == 45 || bit == 41 || bit == 10));
    }
    reset();
    iommu::TakeoverPlan plan;
    assert(plan.prepare(firmware, discovery, catalog, config) && plan.count() == 2);
    assert(plan.unit(0)->members == 2 && plan.unit(0)->requesters == 1);
    assert(plan.unit(1)->members == 2 && plan.unit(1)->requesters == 2);
    iommu::Scope scope;
    assert(!plan.consume(0, scope) && !plan.covers(0, 0x2000));
    assert(plan.quiesce(0, provider) && visited == 3 && platforms == 1);
    assert(commands[2] & 4); // Other unit is neither touched nor authorized.
    assert(plan.consume(0, scope) && scope.segment == 7 && scope.registers == 0x90000000);
    assert(plan.covers(0, 0x2000) && !plan.covers(0, 0x2010));
    assert(!plan.consume(0, scope) && !plan.quiesce(0, provider));
    assert(plan.quiesce(1, provider) && visited == 15 && plan.consume(1, scope));
    assert(scope.segment == 9 && scope.registers == 0x91000000);

    reset();
    iommu::TakeoverPlan partial;
    assert(partial.prepare(firmware, discovery, catalog, config));
    reject = 1;
    assert(!partial.quiesce(0, provider) && visited == 3 && !(commands[0] & 4));
    assert(partial.unit(0)->state == iommu::TakeoverState::retained);
    assert(!partial.consume(0, scope) && !partial.quiesce(0, provider));
    assert(partial.quiesce(1, provider) && partial.consume(1, scope));

    reset();
    catalog.records[1].obligations |= pci::unsupported_extension;
    iommu::TakeoverPlan scoped;
    assert(scoped.prepare(firmware, discovery, catalog, config) && scoped.count() == 2);
    assert(scoped.unit(0)->state == iommu::TakeoverState::refused &&
           scoped.unit(0)->refusal == iommu::ScopeError::unsupported);
    assert(!scoped.quiesce(0, provider) && !scoped.consume(0, scope) && !visited && !platforms);
    assert(scoped.quiesce(1, provider) && visited == 12 && scoped.consume(1, scope));
    assert(commands[0] & 4); // Refused segment was not touched by the provider.

    reset();
    catalog.records[1].obligations |= pci::unsupported_extension;
    catalog.records[2].group = 1; // Shared isolation dependency crosses units.
    iommu::TakeoverPlan connected;
    assert(connected.prepare(firmware, discovery, catalog, config));
    assert(connected.unit(0)->state == iommu::TakeoverState::refused &&
           connected.unit(1)->state == iommu::TakeoverState::refused);
    assert(!connected.quiesce(1, provider) && !platforms);

    reset();
    catalog.records[1].obligations |= pci::unsupported_extension;
    put(firmware.dmar.bytes + 64 + 8, 0x90000000, 8); // Refusal cannot hide overlap.
    iommu::TakeoverPlan refused_overlap;
    assert(!refused_overlap.prepare(firmware, discovery, catalog, config) &&
           refused_overlap.scope_error() == iommu::ScopeError::ambiguous);

    reset();
    catalog.records[0].group = 0;
    iommu::TakeoverPlan missing_group;
    assert(!missing_group.prepare(firmware, discovery, catalog, config));

    reset();
    auto* specific = firmware.dmar.bytes + 64;
    specific[4] = 0;
    put(specific + 6, 7, 2);
    specific[16] = 1;
    specific[17] = 8;
    specific[21] = 33;
    specific[22] = 1; // Child of conventional bridge aliases its parent RID.
    firmware.dmar.records[1].length = 24;
    firmware.dmar.length = 88;
    iommu::TakeoverPlan split_alias;
    assert(!split_alias.prepare(firmware, discovery, catalog, config) &&
           split_alias.scope_error() == iommu::ScopeError::ambiguous);

    reset();
    specific = firmware.dmar.bytes + 64;
    specific[4] = 0;
    put(specific + 6, 7, 2);
    specific[16] = 1;
    specific[17] = 8;
    specific[21] = 32;
    specific[22] = 2;
    firmware.dmar.records[1].length = 24;
    firmware.dmar.length = 88;
    for (unsigned i = 2; i < 4; ++i) {
        discovery.inventory.functions[i].address.segment = 7;
        catalog.records[i].address.segment = 7;
        catalog.records[i].group = i;
    }
    catalog.groups = 3;
    catalog.records[0].obligations |= pci::unsupported_extension;
    iommu::TakeoverPlan segment;
    assert(segment.prepare(firmware, discovery, catalog, config) && segment.count() == 2);
    assert(segment.unit(0)->state == iommu::TakeoverState::refused &&
           segment.unit(1)->state == iommu::TakeoverState::refused);

    reset();
    iommu::TakeoverPlan resumed;
    assert(resumed.prepare(firmware, discovery, catalog, config));
    restart = true;
    assert(!resumed.quiesce(0, provider) && resumed.failed_at() == 0);

    reset();
    iommu::TakeoverPlan stale;
    assert(stale.prepare(firmware, discovery, catalog, config) && stale.quiesce(0, provider));
    ++catalog.epoch;
    assert(!stale.consume(0, scope) && stale.unit(0)->state == iommu::TakeoverState::retained);

    reset();
    iommu::TakeoverPlan alias;
    ++catalog.records[1].requester;
    assert(!alias.prepare(firmware, discovery, catalog, config) && !alias.count());
    assert(alias.scope_error() == iommu::ScopeError::ambiguous);

    reset();
    iommu::TakeoverPlan reserved;
    firmware.dmar.records[1].type = 1;
    assert(!reserved.prepare(firmware, discovery, catalog, config) && !reserved.count());
    assert(reserved.scope_error() == iommu::ScopeError::reserved && !visited);

    reset();
    iommu::TakeoverPlan unknown;
    firmware.dmar.records[1].type = 4;
    assert(!unknown.prepare(firmware, discovery, catalog, config) && !unknown.count());
    assert(unknown.scope_error() == iommu::ScopeError::unsupported);

    reset();
    iommu::TakeoverPlan overlap;
    firmware.dmar.bytes[48 + 5] = 1; // First unit occupies two register pages.
    put(firmware.dmar.bytes + 64 + 8, 0x90001000, 8);
    assert(!overlap.prepare(firmware, discovery, catalog, config));
    assert(overlap.scope_error() == iommu::ScopeError::ambiguous);

    reset();
    iommu::TakeoverPlan changed_count;
    assert(changed_count.prepare(firmware, discovery, catalog, config));
    discovery.inventory.count = catalog.count = 3;
    assert(!changed_count.quiesce(0, provider));

    reset();
    iommu::TakeoverPlan incomplete;
    discovery.state = pci::DiscoveryState::partial;
    assert(!incomplete.prepare(firmware, discovery, catalog, config));
    // A trusted physical review is separate from the virtual default. Retain
    // one endpoint's exact firmware reservation; all other sources must stop.
    reset();
    auto* rmrr = firmware.dmar.bytes + 80;
    firmware.dmar.count = 3;
    firmware.dmar.length = 112;
    firmware.dmar.records[2] = {80, 32, 1};
    put(rmrr + 6, 9, 2);
    put(rmrr + 8, 0x7c000000, 8);
    put(rmrr + 16, 0x807fffff, 8);
    rmrr[24] = 1;
    rmrr[25] = 8;
    rmrr[29] = 32;
    rmrr[30] = 2;
    bool approved = true;
    const iommu::PhysicalTakeoverPolicy physical{
        &approved, [](void* p, const pci::Function& f, const iommu::Scope&,
                      const iommu::ReservedMemory* ranges, size_t count) {
            return *static_cast<bool*>(p) &&
                   (f.device_id == 2
                        ? count == 1 && ranges[0].begin == 0x7c000000 && ranges[0].end == 0x80800000
                        : !count);
        }};
    // Two independent firmware requesters on the same VT-d engine. Each
    // policy review must see only the reservation covering that requester.
    {
        firmware.dmar.count = 4;
        firmware.dmar.length = 144;
        firmware.dmar.records[3] = {112, 32, 1};
        auto* second = rmrr + 32;
        __builtin_memcpy(second, rmrr, 32);
        put(second + 8, 0x9000000, 8);
        put(second + 16, 0x9000fff, 8);
        second[30] = 3;
        iommu::TakeoverPlan multiple;
        const iommu::PhysicalTakeoverPolicy per_device{
            nullptr, [](void*, const pci::Function& f, const iommu::Scope&,
                        const iommu::ReservedMemory* ranges, size_t n) {
                if (f.device_id < 2)
                    return !n;
                return n == 1 && ranges[0].begin == (f.device_id == 2 ? 0x7c000000u : 0x9000000u);
            }};
        assert(multiple.prepare_physical(firmware, discovery, catalog, config, per_device));
        assert(multiple.preserved(1)->requester == 0x2010);
        assert(multiple.preserved(1, 1)->requester == 0x2018);
        assert(!multiple.preserved(1, 2));
        firmware.dmar.count = 3;
        firmware.dmar.length = 112;
    }
    iommu::TakeoverPlan strict;
    assert(!strict.prepare(firmware, discovery, catalog, config));
    catalog.records[2].obligations |= pci::unsupported_extension;
    iommu::TakeoverPlan physical_plan;
    assert(physical_plan.prepare_physical(firmware, discovery, catalog, config, physical));
    assert(!physical_plan.preserved(0));
    assert(physical_plan.preserved(1)->requester == 0x2010);
    assert(physical_plan.quiesce(0, provider));
    assert(!physical_plan.consume(0, scope)); // Whole platform must be ready.
    assert(physical_plan.unit(0)->state == iommu::TakeoverState::ready);
    const iommu::TakeoverProvider keep{
        nullptr, platform, [](void*, size_t i, const pci::Function&, const iommu::Scope&) {
            if (i != 2)
                commands[i] &= ~4u;
            return true;
        }};
    assert(physical_plan.quiesce(1, keep) && (commands[2] & 4));
    assert(physical_plan.consume(0, scope));
    approved = false; // Live ownership/capability check changes before publication.
    assert(!physical_plan.consume(1, scope));
    assert(physical_plan.unit(0)->state == iommu::TakeoverState::retained);

    approved = true;
    iommu::TakeoverPlan retained;
    assert(retained.prepare_physical(firmware, discovery, catalog, config, physical));
    assert(retained.quiesce(0, provider) && retained.quiesce(1, keep));
    assert(retained.consume(0, scope) && retained.consume(1, scope));
    assert(retained.covers(1, 0x2010) && (commands[2] & 4));
    reset();
    // Configuration-only host function: explicit physical review only. It
    // receives no preserved DMA context and the virtual BME rule is unchanged.
    bool allow_fixed = true;
    const iommu::PhysicalTakeoverPolicy fixed{
        &allow_fixed,
        [](void*, const pci::Function&, const iommu::Scope&, const iommu::ReservedMemory*,
           size_t n) { return n == 0; },
        [](void* p, const pci::Function& f) { return *static_cast<bool*>(p) && f.device_id == 0; }};
    iommu::TakeoverPlan host;
    assert(host.prepare_physical(firmware, discovery, catalog, config, fixed));
    const iommu::TakeoverProvider keep_host{
        nullptr, platform, [](void*, size_t i, const pci::Function&, const iommu::Scope&) {
            if (i)
                commands[i] &= ~4u;
            return true;
        }};
    assert(host.quiesce(0, keep_host) && host.quiesce(1, keep_host));
    assert(!host.preserved(0));
    allow_fixed = false;
    assert(!host.consume(0, scope));
    reset();
    allow_fixed = true;
    auto gated = fixed;
    gated.block_requester = [](const pci::Function& f) { return f.device_id == 0; };
    iommu::TakeoverPlan blocked;
    assert(blocked.prepare_physical(firmware, discovery, catalog, config, gated));
    assert(blocked.quiesce(0, keep_host) && blocked.quiesce(1, keep_host));
    assert(blocked.consume(0, scope) && (commands[0] & 4));
    assert(!blocked.covers(0, catalog.records[0].requester));
    // A physical AMD provider uses strict IVRS routing. IVMD records still
    // require separate support, even if the provider would approve the device.
    reset();
    discovery.inventory.count = catalog.count = catalog.groups = 1;
    firmware.dmar.reset();
    auto& ivrs = firmware.ivrs;
    ivrs.understood = true;
    ivrs.length = 92;
    ivrs.count = 1;
    ivrs.records[0] = {48, 44, 0x11};
    put(ivrs.bytes + 52, 2, 2);
    put(ivrs.bytes + 56, 0xf7600000, 8);
    put(ivrs.bytes + 64, 7, 2);
    ivrs.bytes[88] = 1; // All devices on segment seven.
    iommu::TakeoverPlan physical_amd;
    assert(physical_amd.prepare_physical(firmware, discovery, catalog, config, fixed));
    assert(physical_amd.quiesce(0, provider) && physical_amd.consume(0, scope));
    assert(scope.vendor == iommu::Vendor::amd && !physical_amd.preserved(0));
    // The same configuration function outside the device range is still
    // quiesced and verified, but can never receive a DMA domain.
    ivrs.bytes[88] = 2;
    put(ivrs.bytes + 89, UINT16_MAX, 2);
    auto root_only = fixed;
    root_only.platform_function = [](const pci::Function& f, iommu::Scope& source) {
        source = {
            iommu::Vendor::amd,
            0xf7600000,
            f.address.segment,
            static_cast<uint16_t>(f.address.bus << 8 | f.address.device << 3 | f.address.function),
            2,
            4};
        return true;
    };
    iommu::TakeoverPlan control_only;
    assert(control_only.prepare_physical(firmware, discovery, catalog, config, root_only));
    assert(control_only.quiesce(0, provider) && control_only.consume(0, scope));
    assert(!control_only.covers(0, scope.requester));
    ivrs.bytes[88] = 1;
    ivrs.records[1] = {92, 32, 0x20};
    ivrs.count++;
    ivrs.length += 32;
    iommu::TakeoverPlan reserved_amd;
    assert(!reserved_amd.prepare_physical(firmware, discovery, catalog, config, fixed));
    assert(reserved_amd.scope_error() == iommu::ScopeError::reserved);
    std::puts(
        "PASS: whole-unit takeover, multiple segments/units, aliases, epoch, retained failure and no partial activation");
}

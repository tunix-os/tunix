// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <initializer_list>
#include <kernel/iommu_scope.hpp>
#include <kernel/device_event.hpp>
#include <kernel/iommu_queue.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace kernel;

namespace {
acpi::IoFirmware firmware;
pci::Inventory inventory;
uint32_t bridge_type = 7 << 4;

bool read(void*, pci::Address, uint16_t, unsigned, uint32_t& value) {
    value = bridge_type;
    return true;
}

pci::Config config{nullptr, read, 4096};

void put(uint8_t* p, uint64_t v, unsigned size) {
    for (unsigned i = 0; i < size; ++i) {
        p[i] = v >> (i * 8);
    }
}

void reset() {
    firmware.reset();
    for (auto* table : {&firmware.dmar, &firmware.ivrs}) {
        table->bytes = static_cast<uint8_t*>(memory::allocate_zeroed(1, 512));
        table->records = static_cast<acpi::IoTable::Record*>(
            memory::allocate_zeroed(8, sizeof(acpi::IoTable::Record)));
        assert(table->bytes && table->records);
    }
    inventory = {};
    assert(inventory.functions.ensure(3));
    inventory.count = 2;
    inventory.functions[0].address = {0, 1, 0, 0};
    inventory.functions[0].header = 1;
    inventory.functions[0].parent = SIZE_MAX;
    inventory.functions[0].secondary = 2;
    inventory.functions[0].subordinate = 2;
    inventory.functions[0].capabilities[pci::pcie] = 0x40;
    inventory.functions[1].address = {0, 2, 1, 0};
    inventory.functions[1].parent = 0;
    bridge_type = 7 << 4;
}

void dmar() {
    auto& table = firmware.dmar;
    table.length = 64;
    table.count = 1;
    table.understood = true;
    table.records[0] = {48, 16, 0};
    auto* p = table.bytes + 48;
    p[4] = 1;
    put(p + 8, 0xfed90000, 8);
}

void ivrs() {
    auto& table = firmware.ivrs;
    table.length = 96;
    table.count = 1;
    table.understood = true;
    table.records[0] = {48, 48, 0x11};
    auto* p = table.bytes + 48;
    put(p + 4, 0x10, 2);
    put(p + 8, 0xfed80000, 8);
    p[40] = 0x42;
    put(p + 41, 0x208, 2);
    put(p + 45, 0x200, 2);
}
}

int main() {
    reset();
    iommu::Scope result;
    ivrs();
    auto* header = firmware.ivrs.bytes + 48;
    put(header + 4, 0x532b, 2);
    put(header + 6, 0x70, 2);
    put(header + 8, 0x230008000ull, 8);
    put(header + 16, 9, 2);
    pci::Config relocated{
        nullptr,
        [](void*, pci::Address addr, uint16_t at, unsigned width, uint32_t& value) {
            if (addr != pci::Address{9, 0x53, 5, 3} || width != 4)
                return false;
            switch (at) {
            case 8:
                value = 0x08060001;
                return true;
            case 0x70:
                value = 0x0f;
                return true;
            case 0x74:
                value = 0x30008001;
                return true;
            case 0x78:
                value = 2;
                return true;
            default:
                return false;
            }
        },
        4096};
    assert(iommu::identify_amd_unit(firmware.ivrs, 0, relocated, result));
    assert(result.registers == 0x230008000ull && result.segment == 9 && result.unit_id == 0x532b);
    header[12] ^= 1;
    assert(!iommu::identify_amd_unit(firmware.ivrs, 0, relocated, result));
    reset();
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::absent);
    dmar();
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::none);
    assert(result.vendor == iommu::Vendor::intel && result.requester == 0x200 &&
           result.registers == 0xfed90000);
    // A conventional bridge aliases to its own BDF, not its secondary bus.
    inventory.functions[0].capabilities[pci::pcie] = 0;
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::none);
    assert(result.requester == 0x100);
    inventory.functions[0].parent = 0;
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::topology);
    reset();
    dmar();
    auto& table = firmware.dmar;
    table.records[1] = {64, 16, 0};
    std::memcpy(table.bytes + 64, table.bytes + 48, 16);
    table.count = 2;
    table.length = 80;
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::ambiguous);
    table.records[1].type = 1;
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::reserved);
    reset();
    dmar();
    auto* p = firmware.dmar.bytes + 48;
    p[4] = 0;
    p[16] = 2;
    p[17] = 8;
    p[21] = 1;
    p[22] = 0;
    p[23] = 0;
    firmware.dmar.records[0].length = 24;
    firmware.dmar.length = 72;
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::none);
    p[16] = 1; // An endpoint scope cannot name a bridge.
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::topology);
    reset();
    ivrs();
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::none);
    assert(result.vendor == iommu::Vendor::amd && result.requester == 0x200);
    firmware.ivrs.bytes[48 + 45] = 1;
    assert(iommu::resolve(firmware, inventory, config, 1, result) ==
           iommu::ScopeError::unsupported);
    reset();
    ivrs();
    auto& amd = firmware.ivrs;
    // Alias range uses its explicit endpoint; preserve sharing across functions.
    amd.bytes[88] = 0x43;
    put(amd.bytes + 89, 0x200, 2);
    amd.bytes[96] = 4;
    put(amd.bytes + 97, 0x2ff, 2);
    amd.length = 100;
    amd.records[0].length = 52;
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::none);
    inventory.functions[1].address.function = 7;
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::none);
    assert(result.requester == 0x200);
    // Consistent IVHD alternatives select the richer format; inconsistent scope
    // bytes and overlapping unit ownership refuse authority transactionally.
    amd.records[1] = {100, 36, 0x10};
    std::memcpy(amd.bytes + 100, amd.bytes + 48, 24);
    std::memcpy(amd.bytes + 124, amd.bytes + 88, 12);
    amd.count = 2;
    amd.length = 136;
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::none);
    amd.bytes[129] ^= 1;
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::ambiguous);
    assert(!result.registers);
    reset();
    ivrs();
    dmar();
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::ambiguous);
    reset();
    dmar();
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::none);
    uint16_t source = 0xdead;
    assert(iommu::resolve_ioapic(firmware, result, 0, source) == iommu::ScopeError::unsupported);
    table.bytes[37] = 1;
    assert(iommu::resolve_ioapic(firmware, result, 0, source) == iommu::ScopeError::absent);
    auto* e = table.bytes + 64;
    e[0] = 3;
    e[1] = 8;
    e[4] = 0;
    e[5] = 0xff;
    e[6] = 31;
    e[7] = 0;
    table.records[0].length = 24;
    table.length = 72;
    assert(iommu::resolve_ioapic(firmware, result, 0, source) == iommu::ScopeError::none);
    assert(source == 0xfff8);
    result.registers += 4096;
    assert(iommu::resolve_ioapic(firmware, result, 0, source) == iommu::ScopeError::absent);
    assert(source == 0xfff8); // Transactional failure.
    result.registers -= 4096;
    std::memcpy(e + 8, e, 8);
    table.records[0].length = 32;
    table.length = 80;
    assert(iommu::resolve_ioapic(firmware, result, 0, source) == iommu::ScopeError::ambiguous);

    // A scope owned by a different engine is absent locally, but duplicate
    // ownership is ambiguous globally, including for a PCI-only engine.
    table.records[0].length = 24;
    table.records[1] = table.records[0];
    table.records[1].offset = 72;
    std::memcpy(table.bytes + 72, table.bytes + 48, 24);
    table.bytes[80] ^= 0x10; // Distinct register aperture.
    table.count = 2;
    table.length = 96;
    result.registers += 8192;
    assert(iommu::resolve_ioapic(firmware, result, 0, source) == iommu::ScopeError::ambiguous);
    table.count = 1;
    e[1] = 10; // Unsupported multihop IOAPIC path cannot become local absence.
    assert(iommu::resolve_ioapic(firmware, result, 0, source) == iommu::ScopeError::topology);

    e[5] = 1;
    e[6] = e[7] = 0;
    e[8] = 31;
    e[9] = 2;
    table.records[0].length = 26;
    result.registers = 0xfed90000;
    uint8_t io_flags;
    assert(iommu::inspect_ioapic(firmware, result, 0, source, io_flags, &inventory) ==
           iommu::ScopeError::none);
    assert(source == 0x2fa);
    inventory.functions[0].header = 0;
    assert(iommu::inspect_ioapic(firmware, result, 0, source, io_flags, &inventory) ==
           iommu::ScopeError::topology);

    // AMD special-device entries name the IOAPIC requester explicitly. A
    // consistent legacy/extended pair is one owner; duplicates are ambiguous.
    reset();
    ivrs();
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::none);
    amd.records[0].length = 56;
    amd.length = 104;
    auto* special = amd.bytes + 96;
    special[0] = 0x48;
    special[4] = 3;
    put(special + 5, 0x14, 2);
    special[7] = 1;
    assert(iommu::check_amd_endpoint(amd, result, 0x14) == iommu::ScopeError::ambiguous);
    assert(iommu::check_amd_endpoint(amd, result, 0x15) == iommu::ScopeError::none);
    source = 0xdead;
    assert(iommu::resolve_ioapic(firmware, result, 0, source) == iommu::ScopeError::absent);
    assert(source == 0xdead);
    assert(iommu::resolve_ioapic(firmware, result, 3, source) == iommu::ScopeError::none);
    assert(source == 0x14);
    amd.records[1] = {104, 40, 0x10};
    std::memcpy(amd.bytes + 104, amd.bytes + 48, 24);
    std::memcpy(amd.bytes + 128, amd.bytes + 88, 16);
    amd.count = 2;
    amd.length = 144;
    assert(iommu::resolve_ioapic(firmware, result, 3, source) == iommu::ScopeError::none);
    uint8_t settings = 0;
    // The legacy and extended IVHDs must agree on settings as well as identity.
    amd.bytes[139] = 0xd7;
    assert(iommu::inspect_ioapic(firmware, result, 3, source, settings) ==
           iommu::ScopeError::ambiguous);
    amd.bytes[139] = 0;
    amd.bytes[141] ^= 1;
    assert(iommu::resolve_ioapic(firmware, result, 3, source) == iommu::ScopeError::ambiguous);
    assert(source == 0x14);
    amd.bytes[141] ^= 1;
    amd.records[1] = {104, 56, 0x11};
    std::memcpy(amd.bytes + 104, amd.bytes + 48, 56);
    amd.length = 160;
    assert(iommu::resolve_ioapic(firmware, result, 3, source) == iommu::ScopeError::ambiguous);
    amd.count = 1;
    special[3] = 0xd7; // F34 APIC 32 requests special transaction pass bits.
    uint8_t flags = 0;
    assert(iommu::inspect_ioapic(firmware, result, 3, source, flags) == iommu::ScopeError::none);
    assert(source == 0x14 && flags == 0xd7);
    assert(iommu::resolve_ioapic(firmware, result, 3, source) == iommu::ScopeError::unsupported);
    special[7] = 2; // Same numeric handle, separate HPET handle space.
    assert(iommu::inspect_ioapic(firmware, result, 3, source, flags) == iommu::ScopeError::absent);
    assert(iommu::inspect_amd_special(firmware, result, iommu::AmdSpecial::hpet, 3, source,
                                      flags) == iommu::ScopeError::none);
    assert(source == 0x14 && flags == 0xd7);
    special[7] = 1;
    special[3] = 0;
    amd.records[0].length = 52;
    assert(iommu::resolve_ioapic(firmware, result, 3, source) == iommu::ScopeError::topology);

    // Physical handoff inspection exposes the exact reservation without relaxing
    // the production admission gate. A PCIe-to-PCI alias inherits it as well.
    reset();
    dmar();
    auto& reserved = firmware.dmar;
    reserved.count = 2;
    reserved.length = 96;
    reserved.records[1] = {64, 32, 1};
    auto* rmrr = reserved.bytes + 64;
    put(rmrr + 8, 0x7c000000, 8);
    put(rmrr + 16, 0x807fffff, 8);
    rmrr[24] = 1;
    rmrr[25] = 8;
    rmrr[29] = 2;
    rmrr[30] = 1;
    iommu::ReservedMemory ranges[2];
    size_t ranges_count = 99;
    assert(iommu::inspect_intel_route(firmware, inventory, config, 1, result, ranges, 2,
                                      ranges_count) == iommu::ScopeError::none);
    assert(ranges_count == 1 && ranges[0].begin == 0x7c000000 && ranges[0].end == 0x80800000);
    assert(result.requester == 0x200 && result.registers == 0xfed90000);
    assert(iommu::resolve(firmware, inventory, config, 1, result) == iommu::ScopeError::reserved);
    assert(iommu::inspect_intel_route(firmware, inventory, config, 1, result, nullptr, 0,
                                      ranges_count) == iommu::ScopeError::reserved);
    assert(ranges_count == 0 && !result.registers);
    inventory.count = 3;
    inventory.functions[2] = inventory.functions[1];
    inventory.functions[2].address.device = 2;
    assert(iommu::inspect_intel_route(firmware, inventory, config, 2, result, ranges, 2,
                                      ranges_count) == iommu::ScopeError::none);
    assert(iommu::resolve_unreserved(firmware, inventory, config, 2, result) ==
           iommu::ScopeError::reserved);
    assert(ranges_count == 1); // Same conventional-bus requester alias.
    bridge_type = 4 << 4;      // Native PCIe path: no requester alias.
    assert(iommu::inspect_intel_route(firmware, inventory, config, 2, result, ranges, 2,
                                      ranges_count) == iommu::ScopeError::none);
    assert(ranges_count == 0);
    assert(iommu::resolve_unreserved(firmware, inventory, config, 2, result) ==
           iommu::ScopeError::none);
    rmrr[30] = 5; // A missing scoped requester blocks inspection.
    assert(iommu::inspect_intel_route(firmware, inventory, config, 2, result, ranges, 2,
                                      ranges_count) == iommu::ScopeError::topology);
    rmrr[30] = 1;
    put(rmrr + 16, UINT64_MAX, 8);
    assert(iommu::inspect_intel_route(firmware, inventory, config, 1, result, ranges, 2,
                                      ranges_count) == iommu::ScopeError::unsupported);
    put(rmrr + 16, 0x807fffff, 8);
    rmrr[24] = 3; // Interrupt scopes are not DMA reservations.
    assert(iommu::inspect_intel_route(firmware, inventory, config, 1, result, ranges, 2,
                                      ranges_count) == iommu::ScopeError::unsupported);

    device::Event event;
    using iommu::QueueSpace;
    const unsigned queue_sizes[]{iommu::intel_queue_bytes, iommu::amd_queue_bytes};
    for (auto bytes : queue_sizes) {
        const unsigned entries = bytes / iommu::descriptor_bytes;
        const unsigned reserve = iommu::retirement_reserve;
        for (unsigned head = 0; head < bytes; head += iommu::descriptor_bytes) {
            for (unsigned used = 0; used < entries; ++used) {
                const unsigned tail = (head + used * iommu::descriptor_bytes) % bytes;
                // Normal setup needs twelve entries. Cleanup uses the reserve.
                assert(iommu::queue_space(bytes, head, tail, 12, reserve) ==
                       (used <= entries - 1 - 12 - reserve ? QueueSpace::ready : QueueSpace::busy));
                assert(iommu::queue_space(bytes, head, tail, 5, 0) ==
                       (used <= entries - 1 - 5 ? QueueSpace::ready : QueueSpace::busy));
            }
        }
        const unsigned full = (entries - 1 - reserve) * iommu::descriptor_bytes;
        assert(iommu::queue_space(bytes, 0, full, 1, reserve) == QueueSpace::busy);
        assert(iommu::queue_space(bytes, 0, full, 10, 0) == QueueSpace::ready);
        assert(iommu::queue_space(bytes, bytes, 0, 1, 0) == QueueSpace::invalid);
        assert(iommu::queue_space(bytes, 1, 0, 1, 0) == QueueSpace::invalid);
        assert(iommu::queue_space(bytes, 0, 1, 1, 0) == QueueSpace::invalid);
        assert(iommu::queue_space(bytes, 0, 0, entries - reserve, reserve) == QueueSpace::invalid);
        assert(iommu::queue_space(bytes, 0, 0, 0, 0) == QueueSpace::invalid);
    }
    assert(!event.readable() && !event.acknowledge(0));
    assert(event.publish() && event.sequence == 1 && event.readable());
    for (unsigned i = 0; i < 100000; ++i) {
        assert(!event.publish());
    }
    assert(event.sequence == 1 && !event.acknowledge(0));
    assert(event.acknowledge(1) && !event.readable());
    assert(event.publish() && !event.acknowledge(1));
    event.revoke();
    assert(event.readable() && !event.acknowledge(2) && !event.publish());
    event = {UINT64_MAX, false, false};
    assert(!event.publish() && event.terminal && event.readable());

    // The driver scans before acknowledging. An edge on either side of
    // that scan must leave a fresh, poll-readable generation after ack.
    using Edge = device::Event::Edge;
    event = {};
    assert(event.queue_edge() == Edge::wake);
    assert(event.acknowledge(1) && !event.readable());
    assert(event.queue_edge() == Edge::wake);
    assert(event.queue_edge() == Edge::throttle);
    for (unsigned i = 0; i < 100000; ++i)
        assert(event.queue_edge() == Edge::coalesced);
    assert(!event.acknowledge(1) && event.sequence == 2 && event.rescan);
    assert(event.acknowledge(2) && event.sequence == 3 && event.pending);
    // A pending PCI message can fire as soon as the vector resumes.
    assert(event.queue_edge() == Edge::throttle);
    assert(!event.acknowledge(2) && event.acknowledge(3));
    assert(event.acknowledge(4) && !event.readable());
    event = {UINT64_MAX - 1};
    assert(event.queue_edge() == Edge::wake && event.queue_edge() == Edge::throttle);
    assert(event.acknowledge(UINT64_MAX) && event.terminal && !event.pending);
    assert(event.queue_edge() == Edge::stopped && event.readable());
    event = {};
    assert(event.queue_edge() == Edge::wake && event.queue_edge() == Edge::throttle);
    event.revoke();
    assert(!event.acknowledge(1) && event.queue_edge() == Edge::stopped);
    std::puts("PASS IOMMU scope paths, aliases, alternatives and refusal gates");
}

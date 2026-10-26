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
    firmware = {};
    inventory = {};
    inventory.count = 2;
    inventory.functions[0].address = {0, 1, 0, 0};
    inventory.functions[0].header = 1;
    inventory.functions[0].parent = UINT16_MAX;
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
    iommu::Scope result;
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
    amd.bytes[141] ^= 1;
    assert(iommu::resolve_ioapic(firmware, result, 3, source) == iommu::ScopeError::ambiguous);
    assert(source == 0x14);
    amd.bytes[141] ^= 1;
    amd.records[1] = {104, 56, 0x11};
    std::memcpy(amd.bytes + 104, amd.bytes + 48, 56);
    amd.length = 160;
    assert(iommu::resolve_ioapic(firmware, result, 3, source) == iommu::ScopeError::ambiguous);
    amd.count = 1;
    special[3] = 1;
    assert(iommu::resolve_ioapic(firmware, result, 3, source) == iommu::ScopeError::unsupported);
    special[3] = 0;
    amd.records[0].length = 52;
    assert(iommu::resolve_ioapic(firmware, result, 3, source) == iommu::ScopeError::topology);

    device::Event event;
    using iommu::QueueSpace;
    for (unsigned head = 0; head < 4096; head += 16) {
        for (unsigned used = 0; used < 256; ++used) {
            const unsigned tail = (head + used * 16) & 4095;
            // Normal setup needs twelve entries and preserves sixteen slots;
            // two independent five-entry cleanup batches fit in that reserve.
            assert(iommu::queue_space(head, tail, 12, 16) ==
                   (used <= 227 ? QueueSpace::ready : QueueSpace::busy));
            assert(iommu::queue_space(head, tail, 5, 0) ==
                   (used <= 250 ? QueueSpace::ready : QueueSpace::busy));
        }
    }
    assert(iommu::queue_space(0, 239 * 16, 1, 16) == QueueSpace::busy);
    assert(iommu::queue_space(0, 239 * 16, 10, 0) == QueueSpace::ready);
    assert(iommu::queue_space(4096, 0, 1, 0) == QueueSpace::invalid);
    assert(iommu::queue_space(1, 0, 1, 0) == QueueSpace::invalid);
    assert(iommu::queue_space(0, 1, 1, 0) == QueueSpace::invalid);
    assert(iommu::queue_space(0, 0, 240, 16) == QueueSpace::invalid);
    assert(iommu::queue_space(0, 0, 0, 0) == QueueSpace::invalid);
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
    std::puts("PASS IOMMU scope paths, aliases, alternatives and refusal gates");
}

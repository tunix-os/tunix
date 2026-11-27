#include <kernel/pci_resource_plan.hpp>
#include <kernel/acpi.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/debug.hpp>

extern "C" char kernel_phys_start[], kernel_phys_end[];

namespace kernel::pci {
namespace {
constinit ResourcePlan plan;
constinit device::Resource exclusions[ResourcePlan::max_exclusions]{};
size_t excluded;

bool add(device::SpaceKind kind, uint64_t base, uint64_t bytes) {
    if (!bytes)
        return true;
    device::Range range;
    if (excluded == ResourcePlan::max_exclusions || !device::Range::from_size(base, bytes, range))
        return false;
    exclusions[excluded++] = {{kind, 0}, range, 1, device::ClaimKind::exclusive};
    return true;
}

uint64_t address(const uint8_t* p) {
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i)
        value |= uint64_t(p[i]) << (i * 8);
    return value;
}
}

ResourcePlan& platform_resources() {
    return plan;
}

bool prepare_platform_resources(Config config) {
    using device::SpaceKind;
    if (platform_discovery().state != DiscoveryState::complete ||
        !device::firmware_resources(exclusions, ResourcePlan::max_exclusions, excluded))
        return false;
    const auto& boot = memory::boot_information();
    // Architectural low memory contains boot/trampoline/ROM/VGA backing. E820
    // reserved holes are not automatically RAM or a chipset-specific PCI window.
    if (!add(SpaceKind::memory, 0, 0x100000))
        return false;
    for (size_t i = 0; i < boot.region_count(); ++i) {
        uint32_t type;
        auto range = boot.region(i, type);
        if (type != 2 && !add(SpaceKind::memory, range.begin, range.end - range.begin))
            return false;
    }
    const uint64_t kernel_begin = reinterpret_cast<uintptr_t>(kernel_phys_start);
    const uint64_t kernel_end = reinterpret_cast<uintptr_t>(kernel_phys_end);
    const auto storage = memory::boot_storage();
    if (!add(SpaceKind::memory, kernel_begin, kernel_end - kernel_begin) ||
        !add(SpaceKind::memory, storage.begin, storage.end - storage.begin))
        return false;
    memory::Range module;
    for (size_t i = 0; boot.module(i, module); ++i)
        if (!add(SpaceKind::memory, module.begin, module.end - module.begin))
            return false;
    const auto& fb = boot.framebuffer();
    if (!add(SpaceKind::memory, fb.address, fb.bytes))
        return false;
    constexpr device::Range ports[]{{0, 0x10},    {0x20, 0x22},   {0x40, 0x44},  {0x60, 0x61},
                                    {0x64, 0x65}, {0x70, 0x72},   {0x80, 0x81},  {0xa0, 0xa2},
                                    {0xc0, 0xe0}, {0x3f8, 0x400}, {0xcf8, 0xd00}};
    for (auto range : ports)
        if (!add(SpaceKind::io, range.begin, range.end - range.begin))
            return false;
    const auto& p = acpi::platform();
    if (!add(SpaceKind::memory, p.local_apic_address, 4096))
        return false;
    for (size_t i = 0; i < p.io_apic_count; ++i)
        if (!add(SpaceKind::memory, p.io_apics[i].address, 4096))
            return false;
    for (size_t i = 0; i < p.hpet_count; ++i)
        if (!add(p.hpets[i].registers.space == 0 ? SpaceKind::memory : SpaceKind::io,
                 p.hpets[i].registers.address, 4096))
            return false;
    if (p.pm_timer.address &&
        !add(p.pm_timer.space == 0 ? SpaceKind::memory : SpaceKind::io, p.pm_timer.address, 4))
        return false;
    for (size_t i = 0; i < p.io.ecam_count; ++i) {
        uint64_t begin, end;
        if (!ecam_bounds(p.io.ecam[i], begin, end) || !add(SpaceKind::memory, begin, end - begin))
            return false;
    }
    for (size_t i = 0; i < p.io.dmar.count; ++i) {
        auto& r = p.io.dmar.records[i];
        const auto* bytes = p.io.dmar.bytes + r.offset;
        if (r.type == 0 && !add(SpaceKind::memory, address(bytes + 8), 4096ull << bytes[5]))
            return false;
    }
    for (size_t i = 0; i < p.io.ivrs.count; ++i) {
        auto& r = p.io.ivrs.records[i];
        const auto* bytes = p.io.ivrs.bytes + r.offset;
        if ((r.type == 0x10 || r.type == 0x11 || r.type == 0x40) &&
            !add(SpaceKind::memory, address(bytes + 8), 16384))
            return false;
    }
    if (!plan.initialize(acpi::namespace_roots(), platform_inventory(), config, exclusions,
                         excluded))
        return false;
    KLOG(info, "pci", "firmware resource tree ready nodes=%u", uint64_t(plan.count()));
    return true;
}

bool reserve_platform_resource(size_t index, device::SpaceKind kind, device::Range range,
                               uint64_t owner, device::ResourceToken& output,
                               ResourceRefusal* reason) {
    output = {};
    auto result = ResourceRefusal::none;
    if (!plan.ready() || index >= platform_inventory().count || owner <= 1 ||
        (kind != device::SpaceKind::memory && kind != device::SpaceKind::io))
        result = ResourceRefusal::unavailable;
    else if (!device::reserve_ownership({kind, 0}, range, owner))
        result = ResourceRefusal::ownership;
    else if (!plan.claim_device(index, kind, range, owner, output))
        result = ResourceRefusal::routing; // Retain the ledger reservation on failure.
    if (reason)
        *reason = result;
    return result == ResourceRefusal::none;
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_resource_plan.hpp>
#include <kernel/pci_catalog.hpp>
#include <kernel/acpi.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/debug.hpp>

namespace kernel::pci {
namespace {
constinit ResourcePlan plan;
constinit OwnedArray<device::Resource> exclusions;
size_t excluded;

bool add(device::SpaceKind kind, uint64_t base, uint64_t bytes) {
    if (!bytes)
        return true;
    device::Range range;
    if (!device::Range::from_size(base, bytes, range) || !exclusions.ensure(excluded + 1))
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
        !exclusions.ensure(device::ownership_reservations()) ||
        !device::firmware_resources(exclusions.data, exclusions.size, excluded))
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
    const auto image = memory::kernel_image();
    const auto storage = memory::boot_storage();
    if (!add(SpaceKind::memory, image.begin, image.end - image.begin) ||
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
    if (!plan.initialize(acpi::namespace_roots(), platform_inventory(), config, exclusions.data,
                         excluded))
        return false;
    exclusions.reset();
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

namespace {
bool measure_stopped_resources(size_t index, Config config, unsigned bar, size_t prefix_bytes,
                               size_t& bytes) {
    const auto& inventory = platform_inventory();
    if (index >= inventory.count)
        return false;
    const auto& f = inventory.functions[index];
    const auto owner = index + 2;
    const uint64_t rid = (f.address.bus << 8) | (f.address.device << 3) | f.address.function;
    uint64_t base = 0;
    if (prefix_bytes && (!assigned_memory_bar(f, bar, base) || base > UINT64_MAX - prefix_bytes ||
                         !plan.owns_memory(owner, {base, base + prefix_bytes})))
        return false;
    if (!device::owns_resource({device::SpaceKind::configuration, f.address.segment},
                               {rid, rid + 1}, owner) ||
        !verify_catalog_path(platform_catalog(), inventory, config, platform_catalog().epoch,
                             index + 1))
        return false;
    const auto& fw = acpi::platform().io;
    auto* ecam = ecam_for_bus(fw.ecam, fw.ecam_count, f.address.segment, f.address.bus);
    uint64_t address;
    if (!ecam || !ecam_address(*ecam, f.address, 0, 4, address))
        return false;
    auto mapping = memory::map_device({address}, 1);
    if (!mapping.base)
        return false;

    // Expose just this function's command word and six BARs to the probe.
    struct Window {
        Address function;
        uintptr_t base;
        Config input;
    } window{f.address, uintptr_t(mapping.base), config};

    ConfigWriter writer{{&window,
                         [](void* p, Address a, uint16_t o, unsigned w, uint32_t& v) {
                             auto& window = *static_cast<Window*>(p);
                             return a == window.function &&
                                    window.input.read(window.input.context, a, o, w, v);
                         },
                         4096},
                        [](void* p, Address a, uint16_t o, unsigned w, uint32_t v) {
                            auto& window = *static_cast<Window*>(p);
                            if (!(a == window.function))
                                return false;
                            if (o == 4 && w == 2)
                                *reinterpret_cast<volatile uint16_t*>(window.base + o) = v;
                            else if (o >= 0x10 && o <= 0x24 && !(o & 3) && w == 4)
                                *reinterpret_cast<volatile uint32_t*>(window.base + o) = v;
                            else
                                return false;
                            return true;
                        }};
    BarProbe probe;
    const auto probe_error = probe_quiescent(writer, f.address, probe);
    if (probe_error != ProbeError::none) {
        KLOG(error, "pci", "BAR probe failed segment=%u RID=%x error=%u uncertain=%u",
             uint64_t(f.address.segment), rid, uint64_t(probe_error), uint64_t(probe.uncertain));
    }
    bool okay = probe_error == ProbeError::none;
    size_t measured = 0;
    for (unsigned i = 0; okay && i < 6; ++i)
        okay = f.bars[i] == probe.saved[i];
    for (size_t i = 0; okay && i < probe.count; ++i) {
        const auto& observed = probe.bars[i];
        auto range = observed.range;
        if (prefix_bytes && observed.index == bar) {
            if (observed.io || range.begin != base || range.end - base < prefix_bytes) {
                okay = false;
                break;
            }
            measured = range.end - base;
            range.begin += prefix_bytes;
        }
        if (range.end > range.begin) {
            const auto kind = observed.io ? device::SpaceKind::io : device::SpaceKind::memory;
            // A contained endpoint with no driver can leave a whole aperture
            // in the existing ACPI reservation. Do not create a device claim
            // for it or require a PCI routing window that firmware never provided.
            if (!prefix_bytes && device::owns_resource({kind, 0}, range, 0)) {
                KLOG(info, "pci", "firmware retains segment=%u RID=%x BAR=%u range=%x..%x",
                     uint64_t(f.address.segment), rid, uint64_t(observed.index), range.begin,
                     range.end);
                continue;
            }
            device::ResourceToken token;
            ResourceRefusal reason;
            okay = reserve_platform_resource(index, kind, range, owner, token, &reason);
            if (!okay) {
                KLOG(error, "pci",
                     "BAR resource refused segment=%u RID=%x BAR=%u range=%x..%x reason=%u",
                     uint64_t(f.address.segment), rid, uint64_t(observed.index), range.begin,
                     range.end, uint64_t(reason));
            }
        }
    }
    okay = okay && (!prefix_bytes || measured) && restore_decoding(writer, probe);
    if (!memory::unmap_device(mapping))
        debug::panic("pci", "BAR probe configuration mapping retirement failed");
    if (okay)
        bytes = measured;
    return okay;
}
}

bool measure_stopped_bar(size_t index, Config config, unsigned bar, size_t prefix_bytes,
                         size_t& bytes) {
    return prefix_bytes && bar < 6 &&
           measure_stopped_resources(index, config, bar, prefix_bytes, bytes);
}

bool claim_stopped_bars(size_t index, Config config) {
    size_t unused = 0;
    return measure_stopped_resources(index, config, 0, {}, unused);
}
}

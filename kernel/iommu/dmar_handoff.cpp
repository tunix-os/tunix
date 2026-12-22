// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/dmar_handoff.hpp>
#include <kernel/iommu_platform.hpp>
#include <kernel/drivers/intel_stolen.hpp>
#include <kernel/drivers/handoff.hpp>
#include <kernel/drivers/rtl8169.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/acpi_runtime.hpp>
#include <kernel/acpi.hpp>
#include <kernel/thread.hpp>
#include <kernel/usb/xhci.hpp>
#include <kernel/usb/xhci_retirement.hpp>
#include <kernel/nvme.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <new>
#include "../firmware/pci_inventory.hpp"

namespace kernel::iommu::dmar {
namespace {

struct Work {
    pci::Config config{};
    const pci::Inventory* inventory = nullptr;
    uint64_t epoch = 0;
    bool claimed = false, stopped = false, attempted = false, published = false;
    bool verified = false;

    struct Controller {
        OwnedArray<ReservedMemory> preserved;
        device::ControllerStop stop{};
        device::intel_gop::Resources graphics{};
        device::ResourceToken registers{};
        uint64_t base = 0;
        size_t bytes = 0;
    };

    Controller* controllers = nullptr;

    struct Extent {
        device::SpaceKind kind;
        uint64_t begin, end;
    };

    Extent* extents = nullptr;

    size_t extent_count = 0;
};

constinit Work work;

bool read(const pci::Function& f, unsigned offset, unsigned width, uint32_t& value) {
    return work.config.read(work.config.context, f.address, offset, width, value);
}

// Private configuration writer: called only after whole-platform claims and AML
// quiescence. Never write the adjacent status word, including its W1C bits.
bool write16(const pci::Function& f, unsigned offset, uint16_t value) {
    const auto& io = acpi::platform().io;
    const auto* allocation =
        pci::ecam_for_bus(io.ecam, io.ecam_count, f.address.segment, f.address.bus);
    uint64_t physical;
    if (!allocation || !pci::ecam_address(*allocation, f.address, offset, 2, physical))
        return false;
    const auto map = memory::map_device({physical & ~4095ull}, 1);
    if (!map.base)
        return false;
    auto* reg = reinterpret_cast<volatile uint16_t*>(reinterpret_cast<uintptr_t>(map.base) +
                                                     (physical & 4095));
    work.published = true;
    *reg = value;
    const bool okay = *reg == value;
    return memory::unmap_device(map) && okay;
}

bool claim(device::SpaceKind kind, uint64_t begin, uint64_t bytes) {
    if (!bytes || !begin || begin > UINT64_MAX - bytes ||
        work.extent_count == 6 * work.inventory->count)
        return false;
    const auto end = begin + bytes;
    for (size_t i = 0; i < work.extent_count; ++i) {
        const auto& e = work.extents[i];
        if (kind == e.kind && begin < e.end && e.begin < end)
            return false;
    }
    if (kind == device::SpaceKind::memory) {
        const auto& boot = memory::boot_information();
        if (boot.overlaps_module({begin, end}))
            return false;
        const auto overlaps = [&](uint64_t base, uint64_t length) {
            return length && base <= UINT64_MAX - length && begin < base + length && base < end;
        };
        const auto& platform = acpi::platform();
        if (overlaps(platform.local_apic_address, 4096))
            return false;
        for (size_t i = 0; i < platform.io_apic_count; ++i)
            if (overlaps(platform.io_apics[i].address, 4096))
                return false;
        for (size_t i = 0; i < platform.hpet_count; ++i)
            if (overlaps(platform.hpets[i].registers.address, 4096))
                return false;
        for (size_t i = 0; i < platform.io.ecam_count; ++i) {
            uint64_t first, last;
            if (!pci::ecam_bounds(platform.io.ecam[i], first, last) ||
                overlaps(first, last - first))
                return false;
        }
        for (size_t i = 0; i < platform.io.dmar.count; ++i) {
            const auto& record = platform.io.dmar.records[i];
            if (record.type != 0)
                continue;
            const auto* p = platform.io.dmar.bytes + record.offset;
            uint64_t base = 0;
            for (unsigned b = 0; b < 8; ++b)
                base |= uint64_t(p[8 + b]) << (b * 8);
            if (p[5] > 8 || overlaps(base, 4096ull << p[5]))
                return false;
        }
        for (size_t n = 0; n < boot.region_count(); ++n) {
            uint32_t type;
            const auto r = boot.region(n, type);
            if ((type == 1 || type == 3 || type == 4) && begin < r.end && r.begin < end)
                return false;
        }
    }
    // Deliberately retain boot-firmware ownership. There is no resource release,
    // reset/reuse claim or userspace grant in this initial board provider.
    if (!device::reserve_ownership({kind, 0}, {begin, end}, 0))
        return false;
    work.extents[work.extent_count++] = {kind, begin, end};
    return true;
}

bool claim_function(size_t index, const pci::Function& f, const Device& d) {
    if (d.kind == Kind::nvme || d.kind == Kind::xhci) {
        auto& c = work.controllers[index];
        bool from_firmware;
        return pci::assigned_memory_bar(f, 0, c.base) &&
               pci::bootstrap_bar_span(work.config, f, 0, 4096, c.bytes) && c.bytes <= UINT32_MAX &&
               pci::reserve_platform_resource(index, device::SpaceKind::memory,
                                              {c.base, c.base + c.bytes}, index + 2, c.registers) &&
               acpi::handoff_pci_configuration(f.address, index + 2, from_firmware);
    }
    if (d.kind == Kind::inactive) {
        bool from_firmware;
        return acpi::handoff_pci_configuration(f.address, index + 2, from_firmware);
    }
    if (d.kind == Kind::bridge) {
        bool from_firmware;
        if (!acpi::handoff_pci_configuration(f.address, index + 2, from_firmware))
            return false;
    } else if (!device::reserve_ownership({device::SpaceKind::configuration, f.address.segment},
                                          {requester(f), uint64_t(requester(f)) + 1}, 0))
        return false;
    if (d.kind == Kind::graphics) {
        using namespace device::intel_gop;
        GraphicsSnapshot snapshot;
        Resources r;
        if (!discover_resources(work.config, f, snapshot, r) ||
            !claim(device::SpaceKind::memory, r.registers, r.register_bytes) ||
            !claim(device::SpaceKind::memory, r.aperture, r.aperture_bytes) ||
            (r.legacy_io && !claim(device::SpaceKind::io, r.legacy_io, r.legacy_io_bytes)))
            return false;
        work.controllers[index].graphics = r;
        return true;
    }
    for (unsigned b = 0; b < 6; ++b) {
        uint32_t raw;
        if (b >= ((f.header & 0x7f) == 1 ? 2u : 6u))
            break;
        if (!read(f, 0x10 + b * 4, 4, raw) || raw != f.bars[b])
            return false;
        const auto bytes = d.bar_bytes ? d.bar_bytes[b] : 0;
        if (!bytes) {
            if (raw)
                return false;
            continue;
        }
        const bool io = raw & 1;
        const bool wide = !io && (raw & 6) == 4;
        uint64_t base = raw & (io ? ~3u : ~15u);
        if (!io && (raw & 6) && !wide)
            return false;
        if (wide) {
            uint32_t high;
            if (b == 5 || d.bar_bytes[b + 1] || !read(f, 0x14 + b * 4, 4, high) ||
                high != f.bars[b + 1])
                return false;
            base |= uint64_t(high) << 32;
            ++b;
        }
        if (!base || (base & (bytes - 1)) || (io && base + bytes > 65536) ||
            !claim(io ? device::SpaceKind::io : device::SpaceKind::memory, base, bytes))
            return false;
    }
    return true;
}

bool disabled_extensions(const pci::Function& f) {
    const struct {
        pci::Capability cap;
        unsigned offset;
        uint32_t enable;
    } controls[] = {{pci::ats, 6, 1u << 15},
                    {pci::pasid, 6, 1},
                    {pci::pri, 4, 1},
                    {pci::sriov, 8, 1},
                    {pci::ari, 6, 3}};

    for (const auto& c : controls) {
        if (!f.capabilities[c.cap])
            continue;
        uint32_t value;
        if (!read(f, f.capabilities[c.cap] + c.offset, 2, value) || value == 0xffff ||
            (value & c.enable))
            return false;
    }
    return true;
}

bool review(void*, const pci::Function& f, const Scope& scope, const ReservedMemory* ranges,
            size_t count) {
    const auto* d = profile(f);
    if (!d || scope.vendor != Vendor::intel || scope.segment != f.address.segment ||
        !disabled_extensions(f) || pci::platform_catalog().epoch != work.epoch)
        return false;
    uint32_t command;
    if (!read(f, 4, 2, command))
        return false;
    if (d->kind == Kind::graphics) {
        if (!device::intel_gop::supports_preservation(f, count, command))
            return false;
        const auto* prior = work.claimed
                                ? &work.controllers[&f - work.inventory->functions.data].preserved
                                : nullptr;
        if (prior && prior->size != count)
            return false;
        for (size_t n = 0; n < count; ++n) {
            const auto& range = ranges[n];
            if (!memory::boot_information().reserved_dma_memory({range.begin, range.end}) ||
                (prior && ((*prior)[n].begin != range.begin || (*prior)[n].end != range.end)))
                return false;
        }
        return true;
    }
    if (count)
        return false;
    if (d->kind == Kind::host)
        return !(command & 7) || configuration_host_master(f, command);
    if (d->kind == Kind::inactive && (command & 4)) {
        uint32_t power;
        if (!f.capabilities[pci::pm] || !read(f, f.capabilities[pci::pm] + 4, 2, power) ||
            !sleeping_unassigned_bar(f, command, power, 0))
            return false;
    }
    if (d->kind == Kind::nic && !TUNIX_RTL8169_DRIVER && (command & 4))
        return false;
    return !work.stopped || d->kind == Kind::host || !(command & 4);
}

bool fixed_master(void*, const pci::Function& f) {
    // Host/DRAM configuration function, not a programmable DMA engine. It gets
    // no IOMMU context even though its command register reports BME. Unexpected
    // traffic using this RID is blocked and fatal under the board qualification.
    uint32_t command;
    return work.stopped && read(f, 4, 2, command) && configuration_host_master(f, command);
}

bool mask_interrupts(const pci::Function& f) {
    uint32_t control;
    if (const auto cap = f.capabilities[pci::msix]) {
        if (!read(f, cap + 2, 2, control) ||
            !write16(f, cap + 2, (control | (1u << 14)) & ~(1u << 15)))
            return false;
    }
    if (const auto cap = f.capabilities[pci::msi]) {
        if (!read(f, cap + 2, 2, control) || !write16(f, cap + 2, control & ~1u))
            return false;
    }
    uint32_t pin;
    if (!read(f, 0x3d, 1, pin) || pin > 4)
        return false;
    if (pin && (!read(f, 4, 2, control) || !write16(f, 4, control | (1u << 10))))
        return false;
    return true;
}

bool stop_function(size_t index, const pci::Function& f, const Device& d) {
    if (d.kind == Kind::host)
        return true;
    if (!mask_interrupts(f))
        return false;
    if (d.kind == Kind::graphics)
        return true;
    if (d.kind == Kind::xhci || d.kind == Kind::nvme) {
        uint32_t command, power;
        if (!read(f, 4, 2, command) || !(command & 2) || !f.capabilities[pci::pm] ||
            !read(f, f.capabilities[pci::pm] + 4, 2, power) || (power & 3))
            return false;
        auto& c = work.controllers[index];
        if (d.kind == Kind::xhci && !usb::xhci::claim_firmware_registers(index, c.base, c.bytes))
            return false;
        const auto map = memory::map_device({c.base}, c.bytes / 4096);
        if (!map.base)
            return false;
        auto io = device::mapped_controller(map.base, c.bytes);
        const bool okay = d.kind == Kind::xhci
                              ? device::stop_xhci(io, work.controllers[index].stop)
                              : device::stop_nvme(io, work.controllers[index].stop);
        if (!memory::unmap_device(map) || !okay) {
            KLOG(error, "dmar-handoff", "controller stop failed RID=%x error=%u status=%x",
                 uint64_t(requester(f)), uint64_t(work.controllers[index].stop.error),
                 uint64_t(work.controllers[index].stop.last_status));
            return false;
        }
    }
    if (d.kind == Kind::nic && TUNIX_RTL8169_DRIVER) {
        // The whole platform already owns this exact BAR and has masked PCI
        // message delivery. Stop the MAC before containing the endpoint's BME.
        if (f.class_revision != 0x02000015 || (f.bars[2] & 15) != 4)
            return false;
        const auto base = (uint64_t(f.bars[3]) << 32) | (f.bars[2] & ~15u);
        uint32_t command = UINT32_MAX, power = UINT32_MAX;
        if (!f.capabilities[pci::pm] || !read(f, 4, 2, command) ||
            !read(f, f.capabilities[pci::pm] + 4, 2, power))
            return false;
        KLOG(info, "dmar-handoff", "Realtek command=%x PMCSR=%x BAR2=%x", uint64_t(command),
             uint64_t(power), base);
        uint16_t decoding;
        if (!nic_decode_command(f, command, power, decoding) ||
            (decoding != command && !write16(f, 4, decoding)))
            return false;
        const auto map = memory::map_device({base}, 1);
        if (!map.base)
            return false;
        auto io = device::rtl8169::mmio(map.base);

        struct Context {
            device::rtl8169::Io underlying;
            unsigned last_offset = 0, last_width = 0;
            uint32_t last_value = 0;
        } context{io};

        io.context = &context;
        io.read = [](void* p, unsigned o, unsigned w, uint32_t& v) {
            auto& state = *static_cast<Context*>(p);
            state.last_offset = o;
            state.last_width = w;
            v = UINT32_MAX;
            const bool okay = state.underlying.read(state.underlying.context, o, w, v);
            state.last_value = v;
            return okay;
        };
        io.write = [](void* p, unsigned o, unsigned w, uint32_t v) {
            work.published = true;
            auto& underlying = static_cast<Context*>(p)->underlying;
            return underlying.write(underlying.context, o, w, v);
        };
        io.now = [](void*) { return clock::now(); };
        io.pause = [](void*) { thread::sleep_until(clock::now() + 100000); };
        const bool okay = device::rtl8169::stop(io, work.controllers[index].stop);
        if (!memory::unmap_device(map) || !okay) {
            KLOG(error, "dmar-handoff", "Realtek last read register=%x width=%u value=%x",
                 uint64_t(context.last_offset), uint64_t(context.last_width),
                 uint64_t(context.last_value));
            KLOG(error, "dmar-handoff", "Realtek stop failed error=%u status=%x",
                 uint64_t(work.controllers[index].stop.error),
                 uint64_t(work.controllers[index].stop.last_status));
            return false;
        }
    }
    uint32_t command;
    if (!read(f, 4, 2, command) || !write16(f, 4, command & ~4u))
        return false;
    if (const auto cap = f.capabilities[pci::pcie]) {
        const auto deadline = clock::now() + 1000000000;
        uint32_t status;
        do {
            if (!read(f, cap + 0x0a, 2, status))
                return false;
            if (!(status & (1u << 5)))
                break;
            if (clock::now() >= deadline)
                return false;
            thread::sleep_until(clock::now() + 1000000);
        } while (true);
    }
    if (d.kind == Kind::nvme || d.kind == Kind::xhci) {
        auto& c = work.controllers[index];
        if (!pci::measure_stopped_bar(index, work.config, 0, c.bytes, c.bytes))
            return false;
    }
    if (d.kind == Kind::inactive) {
        uint32_t power = 0;
        const auto pm = f.capabilities[pci::pm];
        if (pm && (!read(f, pm + 4, 2, power) || power == UINT16_MAX))
            return false;
        if (power & 3) {
            if (!sleeping_unassigned_bar(f, command, power, 0))
                return false;
        } else if ((command & 4) || !pci::claim_stopped_bars(index, work.config)) {
            return false;
        }
    }
    KLOG(info, "dmar-handoff", "contained RID=%x kind=%u", uint64_t(requester(f)),
         uint64_t(d.kind));
    return true;
}

bool stop_platform_sources() {
    // HPET may be rejected as a timebase on this stepping; it still must not
    // emit firmware FSB messages when interrupt remapping becomes active.
    for (size_t i = 0; i < acpi::platform().hpet_count; ++i) {
        const auto& h = acpi::platform().hpets[i];
        KLOG(info, "dmar-handoff", "checking HPET base=%x space=%u", h.registers.address,
             uint64_t(h.registers.space));
        if (h.registers.space || (h.registers.address & 4095))
            return false;
        const auto map = memory::map_device({h.registers.address}, 1);
        if (!map.base) {
            KLOG(error, "dmar-handoff", "HPET mapping refused");
            return false;
        }
        device::ControllerStop result;
        const device::ControllerControl io{{map.base, 4096,
                                            [](void* p, uint32_t offset, uint32_t& value) {
                                                value = *reinterpret_cast<volatile uint32_t*>(
                                                    reinterpret_cast<uintptr_t>(p) + offset);
                                                return true;
                                            }},
                                           [](void* p, uint32_t offset, uint32_t value) {
                                               work.published = true;
                                               *reinterpret_cast<volatile uint32_t*>(
                                                   reinterpret_cast<uintptr_t>(p) + offset) = value;
                                               return true;
                                           },
                                           nullptr,
                                           nullptr};
        const bool okay = device::stop_hpet_interrupts(io, result);
        KLOG(info, "dmar-handoff", "HPET interrupt containment=%u error=%u last-config=%x",
             uint64_t(okay), uint64_t(result.error), uint64_t(result.last_status));
        if (!memory::unmap_device(map) || !okay)
            return false;
    }
    return true;
}
}

bool plan_handoff(iommu::TakeoverPlan& plan, pci::Config config) {
    if (work.attempted)
        return false;
    work.attempted = true;
    const auto& inventory = pci::platform_inventory();
    if (!memory::boot_information().efi() || !matches_inventory(inventory) ||
        pci::platform_discovery().state != pci::DiscoveryState::complete ||
        !pci::platform_catalog().epoch)
        return false;
    work.config = config;
    work.inventory = &inventory;
    work.epoch = pci::platform_catalog().epoch;
    const auto& fw = acpi::platform().io;
    if (fw.ivrs.length || !fw.dmar.understood || !pci::platform_resources().ready() ||
        !plan.prepare_physical(fw, pci::platform_discovery(), pci::platform_catalog(), config,
                               {nullptr, review, fixed_master}) ||
        !plan.count())
        return false;
    // Match every DRHD, including a unit with no enumerated endpoint. Never
    // start stopping devices beneath a remapper we cannot account for.
    for (size_t i = 0; i < fw.dmar.count; ++i) {
        const auto& record = fw.dmar.records[i];
        if (record.type != 0)
            continue;
        const auto* data = fw.dmar.bytes + record.offset;
        uint64_t base = 0;
        for (unsigned j = 0; j < 8; ++j)
            base |= uint64_t(data[8 + j]) << (8 * j);
        const uint16_t segment = data[6] | uint16_t(data[7]) << 8;
        bool found = false;
        for (size_t u = 0; u < plan.count(); ++u)
            found |=
                plan.unit(u)->scope.registers == base && plan.unit(u)->scope.segment == segment;
        if (!found)
            return false;
    }
    for (size_t u = 0; u < plan.count(); ++u) {
        const auto& unit = *plan.unit(u);
        if (unit.scope.vendor != Vendor::intel || unit.state != TakeoverState::planned)
            return false;
        auto map = memory::map_device({unit.scope.registers}, 1, memory::Access::read_only);
        if (!map.base)
            return false;
        const uint32_t status =
            *reinterpret_cast<volatile const uint32_t*>(uintptr_t(map.base) + 0x1c);
        if (!memory::unmap_device(map))
            debug::panic("vtd", "preflight mapping retirement failed");
        if (status & 0xff800000u)
            return false;
    }
    return preflight_interrupt_routes(plan);
}

bool retire_handoff(iommu::TakeoverPlan& plan, pci::Config config) {
    const auto& inventory = pci::platform_inventory();
    // One stop record per function and at most six BARs per PCI header.
    auto* states = memory::allocate_zeroed(inventory.count, sizeof(Work::Controller),
                                           alignof(Work::Controller));
    auto* extents =
        memory::allocate_zeroed(inventory.count * 6, sizeof(Work::Extent), alignof(Work::Extent));
    if (!states || !extents || !acpi::pause_runtime_delivery()) {
        if (states)
            memory::deallocate(states);
        if (extents)
            memory::deallocate(extents);
        return false;
    }
    work.controllers = new (states) Work::Controller[inventory.count]{};
    work.extents = new (extents) Work::Extent[inventory.count * 6]{};
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        if (!claim_function(i, f, *profile(f))) {
            KLOG(error, "dmar-handoff", "resource claim refused RID=%x", uint64_t(requester(f)));
            KLOG(error, "dmar-handoff", "BARs %x %x %x %x %x %x", uint64_t(f.bars[0]),
                 uint64_t(f.bars[1]), uint64_t(f.bars[2]), uint64_t(f.bars[3]), uint64_t(f.bars[4]),
                 uint64_t(f.bars[5]));
            return false;
        }
    }
    for (size_t u = 0; u < plan.count(); ++u) {
        for (size_t n = 0; const auto* retained = plan.preserved(u, n); ++n) {
            size_t i = 0;
            while (i < inventory.count &&
                   (inventory.functions[i].address.segment != plan.unit(u)->scope.segment ||
                    requester(inventory.functions[i]) != retained->requester))
                ++i;
            if (i == inventory.count || !device::intel_gop::qualify_graphics(
                                            config, inventory, i, work.controllers[i].graphics,
                                            retained->ranges.data, retained->count))
                return false;
            auto& saved = work.controllers[i].preserved;
            if (saved.size || !saved.allocate(retained->count))
                return false;
            for (size_t r = 0; r < retained->count; ++r) {
                const auto range = retained->ranges[r];
                for (size_t j = 0; j < work.extent_count; ++j) {
                    const auto& e = work.extents[j];
                    if (e.kind == device::SpaceKind::memory && e.begin < range.end &&
                        range.begin < e.end)
                        return false;
                }
                saved[r] = range;
            }
        }
    }
    work.claimed = true;
    KLOG(warning, "dmar-handoff", "PCI and reservation review complete; stopping firmware DMA");
    // Stop leaf controllers before closing their upstream bridges. No provider
    // releases old firmware backing or offers these devices to userspace.
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (size_t n = 0; n < inventory.count; ++n) {
            const auto i = pass ? inventory.count - 1 - n : n;
            const auto& f = inventory.functions[i];
            const auto& d = *profile(f);
            if ((d.kind == Kind::bridge) != bool(pass))
                continue;
            if (!stop_function(i, f, d)) {
                uint32_t command = UINT32_MAX, power = UINT32_MAX;
                read(f, 4, 2, command);
                if (f.capabilities[pci::pm])
                    read(f, f.capabilities[pci::pm] + 4, 2, power);
                KLOG(error, "dmar-handoff",
                     "containment failed RID=%x vendor=%x device=%x command=%x PMCSR=%x BAR0=%x",
                     uint64_t(requester(f)), uint64_t(f.vendor), uint64_t(f.device_id),
                     uint64_t(command), uint64_t(power), uint64_t(f.bars[0]));
                return false;
            }
        }
    }
    if (!stop_platform_sources()) {
        KLOG(error, "dmar-handoff", "platform interrupt-source containment failed");
        return false;
    }
    KLOG(info, "dmar-handoff", "platform interrupt sources quiet; verifying whole units");
    work.stopped = true;
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        if (profile(f)->kind != Kind::host)
            continue;
        uint32_t command = UINT32_MAX;
        read(f, 4, 2, command);
        KLOG(info, "dmar-handoff", "host command=%x discovered=%x class/revision=%x",
             uint64_t(command), uint64_t(f.command), uint64_t(f.class_revision));
    }
    const iommu::TakeoverProvider provider{
        nullptr, [](void*, const Scope& s) { return work.stopped && s.vendor == Vendor::intel; },
        [](void*, size_t, const pci::Function&, const Scope&) { return work.stopped; }};
    for (size_t u = 0; u < plan.count(); ++u)
        if (!plan.quiesce(u, provider)) {
            const auto i = plan.failed_at();
            KLOG(error, "dmar-handoff", "unit verification failed unit=%u function=%u", uint64_t(u),
                 uint64_t(i));
            if (i < inventory.count) {
                const auto& f = inventory.functions[i];
                uint32_t command = UINT32_MAX, power = UINT32_MAX;
                read(f, 4, 2, command);
                if (f.capabilities[pci::pm])
                    read(f, f.capabilities[pci::pm] + 4, 2, power);
                KLOG(error, "dmar-handoff", "RID=%x class/revision=%x command=%x PMCSR=%x",
                     uint64_t(requester(f)), uint64_t(f.class_revision), uint64_t(command),
                     uint64_t(power));
            }
            return false;
        }
    work.verified = true;
    if (TUNIX_NVME_BOOT) {
        for (size_t i = 0; i < inventory.count; ++i) {
            const auto& f = inventory.functions[i];
            if (profile(f)->kind == Kind::nvme &&
                !nvme::retain_readonly(i, work.controllers[i].base, work.controllers[i].bytes))
                return false;
        }
    }
    // The firmware leaves ACS disabled. Only the retained, sole-child NIC
    // port changes: require all catalog isolation controls, read back the live
    // state, then finish the boot catalog before any group registry starts.
    if (TUNIX_RTL8169_DRIVER) {
        for (size_t i = 0; i < inventory.count; ++i) {
            if (profile(inventory.functions[i])->kind != Kind::nic)
                continue;
            size_t parent;
            if (!nic_upstream(inventory, i, parent))
                return false;
            while (parent != SIZE_MAX) {
                const auto& bridge = inventory.functions[parent];
                const auto cap = bridge.capabilities[pci::acs];
                uint32_t acs;
                uint16_t controls;
                if (!cap || !read(bridge, cap + 4, 4, acs) || !nic_acs_control(acs, controls) ||
                    !write16(bridge, cap + 6, controls))
                    return false;
                parent = bridge.parent;
            }
        }
        if (!pci::finalize_boot_catalog(config))
            return false;
    }
    // Transfer the already-claimed, halted controller extents to the kernel
    // diagnostic only after every requester in both units passed verification.
    if ((TUNIX_USB_START_TEST || TUNIX_USB_BOOT)) {
        for (size_t i = 0; i < inventory.count; ++i) {
            const auto& f = inventory.functions[i];
            if (profile(f)->kind == Kind::xhci &&
                !usb::xhci::retain(i, work.controllers[i].base, work.controllers[i].bytes))
                return false;
        }
    }
    KLOG(info, "dmar-handoff", "whole platform retained; graphics-only DMA mappings prepared");
    return true;
}

const device::intel_gop::Resources* retained_graphics(size_t function) {
    if (!work.verified || !work.stopped || work.epoch != pci::platform_catalog().epoch ||
        function >= work.inventory->count || !work.controllers[function].preserved.size)
        return nullptr;
    return &work.controllers[function].graphics;
}

bool retained_nic(size_t index, uint64_t bar, size_t bytes) {
    if (!work.verified || !work.claimed || !work.stopped || !work.inventory ||
        index >= work.inventory->count || !bar || bytes != 4096 || (bar & 4095))
        return false;
    const auto& f = work.inventory->functions[index];
    const auto* d = profile(f);
    if (!d || d->kind != Kind::nic || f.class_revision != 0x02000015 ||
        work.controllers[index].stop.state != device::StopState::stopped || (f.bars[2] & 15) != 4 ||
        ((uint64_t(f.bars[3]) << 32) | (f.bars[2] & ~15u)) != bar)
        return false;
    // claim_function covered every assigned aperture before any controller
    // write. The board retains that ownership for the entire boot lifetime.
    for (size_t n = 0; n < work.extent_count; ++n)
        if (work.extents[n].kind == device::SpaceKind::memory && work.extents[n].begin == bar &&
            work.extents[n].end == bar + bytes)
            return true;
    return false;
}

bool retained_nvme(size_t index, uint64_t bar, size_t bytes) {
    if (!work.verified || !work.claimed || !work.stopped || !work.inventory ||
        index >= work.inventory->count || !bar || !bytes)
        return false;
    const auto& f = work.inventory->functions[index];
    const auto& controller = work.controllers[index];
    return (f.class_revision >> 8) == 0x010802 && f.capabilities[pci::msix] &&
           controller.stop.state == device::StopState::stopped && controller.base == bar &&
           controller.bytes == bytes;
}

namespace {
bool enable_upstream(size_t index, iommu::Engine& engine, const iommu::Domain& domain, Kind kind) {
    // Endpoint DMA tables are installed before upstream forwarding. A bridge's
    // forwarding permission is separate from its child's BME authority.
    size_t parent;
    if (!work.verified || !work.inventory || !domain.attached || !domain.tables ||
        engine.vendor() != iommu::Vendor::intel ||
        !device_upstream(*work.inventory, index, kind, parent) ||
        !engine.covers(work.epoch, work.inventory->functions[index].address.segment,
                       domain.requester) ||
        domain.requester != requester(work.inventory->functions[index]) ||
        !pci::verify_catalog_path(pci::platform_catalog(), *work.inventory, work.config, work.epoch,
                                  index + 1))
        return false;
    const auto& f = work.inventory->functions[index];
    const bool retained =
        kind == Kind::nic
            ? retained_nic(index, (uint64_t(f.bars[3]) << 32) | (f.bars[2] & ~15u), 4096)
            : retained_nvme(index, work.controllers[index].base, work.controllers[index].bytes);
    uint32_t command;
    if (!retained || !read(f, 4, 2, command) || (command & 4))
        return false;
    // Check every ancestor before opening the first gate. The endpoint's DMA
    // enable stays clear until the caller finishes its controller setup.
    for (auto i = parent; i != SIZE_MAX; i = work.inventory->functions[i].parent) {
        const auto& bridge = work.inventory->functions[i];
        if (!disabled_extensions(bridge) || !read(bridge, 4, 2, command) || !(command & 2))
            return false;
        if (kind == Kind::nic) {
            uint32_t acs;
            const auto cap = bridge.capabilities[pci::acs];
            if (!cap || !read(bridge, cap + 4, 4, acs) || (acs & 0x001d001d) != 0x001d001d)
                return false;
        }
    }
    for (auto i = parent; i != SIZE_MAX; i = work.inventory->functions[i].parent) {
        const auto& bridge = work.inventory->functions[i];
        if (!read(bridge, 4, 2, command) || (!(command & 4) && !write16(bridge, 4, command | 4u)))
            return false;
    }
    return true;
}
}

bool enable_nvme_upstream(size_t index, iommu::Engine& engine, const iommu::Domain& domain) {
    return enable_upstream(index, engine, domain, Kind::nvme);
}

bool enable_nic_upstream(size_t index, iommu::Engine& engine, const iommu::Domain& domain) {
    return enable_upstream(index, engine, domain, Kind::nic);
}

}

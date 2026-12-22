// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ahci_protocol.hpp>
#include <kernel/iommu_platform.hpp>
#include <kernel/acpi_runtime.hpp>
#include <kernel/amd_iommu_control.hpp>
#include <kernel/clock.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/debug.hpp>
#include <kernel/drivers/handoff.hpp>
#include <kernel/usb/xhci.hpp>
#include <kernel/thread.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/usb/xhci_retirement.hpp>

namespace kernel::iommu {
namespace {
pci::Config boot_config{}; // The boot worker holds the transport through takeover.

bool same_unit(const Scope& a, const Scope& b) {
    return a.registers == b.registers && a.segment == b.segment && a.unit_id == b.unit_id;
}

bool xhci_controller(const pci::Function& f) {
    return (f.class_revision >> 8) == 0x0c0330 && !(f.header & 0x7f);
}

bool cold_unit(const Scope& unit) {
    auto mapping = memory::map_device({unit.registers}, 3, memory::Access::read_only);
    if (!mapping.base)
        return false;
    auto* regs = static_cast<const volatile uint64_t*>(mapping.base);
    const auto control = regs[0x18 / 8], device_table = regs[0], status = regs[0x2020 / 8];
    const bool idle = amd_cold_engine(control, status, regs[0x30 / 8]) && regs[0] == device_table &&
                      regs[0x18 / 8] == control && regs[0x2020 / 8] == status;
    KLOG(info, "handoff", "AMD-Vi control=%x status=%x stable-idle=%u", control, status,
         uint64_t(idle));
    if (!memory::unmap_device(mapping))
        debug::panic("handoff", "AMD-Vi preflight mapping retirement failed");
    return idle;
}

bool enrollable(const pci::Function&, pci::Config);

// A null result means firmware retirement and PCIe drain both completed.
const char* stop_endpoint(size_t index, pci::Config config, const Scope& planned) {
    const auto usb = pci::platform_inventory().functions[index].address;
    uint64_t bytes;
    uint64_t base;
    const uint16_t requester = (uint16_t(usb.bus) << 8) | (usb.device << 3) | usb.function;
    const auto& inventory = pci::platform_inventory();
    const auto& catalog = pci::platform_catalog();
    const auto& fw = acpi::platform().io;
    const auto& f = inventory.functions[index];
    if (f.ambiguous_capabilities || !f.capabilities[pci::pcie] ||
        !pci::assigned_memory_bar(f, 0, base) ||
        !pci::bootstrap_bar_span(config, f, 0, 4096, bytes) || bytes > UINT32_MAX)
        return "identity/capabilities";
    if (!pci::verify_catalog_path(catalog, inventory, config, catalog.epoch, index + 1))
        return "bridge path";
    Scope source{};
    if (resolve(fw, inventory, config, index, source) != ScopeError::none ||
        source.vendor != Vendor::amd || source.requester != requester ||
        !same_unit(source, planned) || !cold_unit(source))
        return "AMD-Vi route or active engine";
    auto check = [&](unsigned at, unsigned width, uint32_t mask, uint32_t expected) {
        uint32_t value;
        value = UINT32_MAX;
        const bool matches = config.read(config.context, usb, at, width, value) &&
                             value != ((width == 4) ? UINT32_MAX : UINT16_MAX) &&
                             (value & mask) == expected;
        if (!matches)
            KLOG(warning, "handoff", "AMD RID=%x cfg[%x]=%x mask=%x expected=%x",
                 uint64_t(requester), uint64_t(at), uint64_t(value), uint64_t(mask),
                 uint64_t(expected));
        return matches;
    };
    // Capability offsets are per function. Recheck the discovered headers
    // before using their controls. Retirement only masks MSI-X in PCI config;
    // it never maps or programs the device's table or pending-bit array.
    const auto msi = f.capabilities[pci::msi], msix = f.capabilities[pci::msix];
    const auto pm = f.capabilities[pci::pm], pcie = f.capabilities[pci::pcie];
    if (!check(pcie, 2, 255, 0x10) || (msi && !check(msi, 2, 255, 5)) ||
        (msix && !check(msix, 2, 255, 0x11)) || (pm && !check(pm, 2, 255, 1)))
        return "PCI capability identity";
    if (!check(0x10, 4, UINT32_MAX, f.bars[0]) ||
        ((f.bars[0] & 7) == 4 && !check(0x14, 4, UINT32_MAX, f.bars[1])) || !check(4, 2, 2, 2) ||
        (pm && !check(pm + 4, 2, 3, 0)))
        return "power/decode";
    uint64_t address;
    const auto* ecam = pci::ecam_for_bus(fw.ecam, fw.ecam_count, usb.segment, usb.bus);
    device::ResourceToken token;
    if (!ecam || !pci::ecam_address(*ecam, usb, 0, 4, address))
        return "ECAM route";
    const auto& plan = pci::platform_resources();
    if (!plan.ready()) {
        KLOG(warning, "handoff", "PCI tree incomplete nodes=%u last bridge RID=%x",
             uint64_t(plan.count()), uint64_t(plan.failed_bridge()));
        if (plan.failed_bridge() != UINT32_MAX) {
            const auto rid = plan.failed_bridge();
            pci::Address bridge{0, uint8_t(rid >> 8), uint8_t((rid >> 3) & 31), uint8_t(rid & 7)};
            uint32_t bus, mem, pref, io;
            if (config.read(config.context, bridge, 0x18, 4, bus) &&
                config.read(config.context, bridge, 0x20, 4, mem) &&
                config.read(config.context, bridge, 0x24, 4, pref) &&
                config.read(config.context, bridge, 0x1c, 2, io))
                KLOG(warning, "handoff", "bridge buses=%x mem=%x pref=%x io=%x", uint64_t(bus),
                     uint64_t(mem), uint64_t(pref), uint64_t(io));
        }
        return "PCI resource tree unavailable";
    }
    pci::ResourceRefusal reason;
    if (!pci::reserve_platform_resource(index, device::SpaceKind::memory,
                                        {base, uint64_t(base) + bytes}, index + 2, token, &reason))
        return reason == pci::ResourceRefusal::ownership ? "USB BAR ownership" : "USB BAR routing";
    // Claim the BAR first. A routing refusal leaves AML configuration access
    // intact. The caller has already paused and drained ACPI runtime delivery.
    bool from_firmware;
    if (!acpi::handoff_pci_configuration(usb, index + 2, from_firmware))
        return "PCI configuration ownership";
    KLOG(info, "handoff", "AMD RID=%x PCI configuration=%s", uint64_t(requester),
         from_firmware ? "transferred from AML" : "claimed");

    if (!usb::xhci::claim_firmware_registers(index, base, bytes))
        return "firmware xHCI capability extent";
    if (const auto* reason =
            usb::xhci::retire_firmware_xhci(address, base, bytes, requester, msi, msix, pcie))
        return reason;
    if (!enrollable(f, config))
        return nullptr;
    size_t measured;
    if (!pci::measure_stopped_bar(index, config, 0, bytes, measured))
        return "stopped controller BAR sizing";
    return usb::xhci::retain(index, base, measured) ? nullptr : "controller enrollment storage";
}
}

namespace {
uint16_t rid(const pci::Function& f) {
    return uint16_t(f.address.bus << 8 | f.address.device << 3 | f.address.function);
}

bool fabric(const pci::Function& f) {
    if (f.class_revision >> 8 == 0x080600) {
        const auto& table = acpi::platform().io.ivrs;
        for (size_t i = 0; i < table.count; ++i) {
            Scope unit;
            if (identify_amd_unit(table, i, boot_config, unit) &&
                unit.segment == f.address.segment && unit.unit_id == rid(f))
                return true;
        }
        return false;
    }
    if ((f.header & 0x7f) == 1) {
        // Port BME forwards downstream traffic. A translating PCI bridge
        // requires separate requester-alias handling and cannot use this path.
        const auto& catalog = pci::platform_catalog();
        const auto index = &f - pci::platform_inventory().functions.data;
        const auto* record = catalog.lookup(catalog.epoch, index + 1);
        return record && record->address == f.address && (f.class_revision >> 8) == 0x060400 &&
               (record->pcie_type == 4 || record->pcie_type == 5 || record->pcie_type == 6);
    }
    // Configuration-only root functions can lie outside the IVHD requester
    // ranges. Verify that decoding and mastering are still off before treating
    // one as fabric. An active host function needs its own handoff protocol.
    if (f.parent != SIZE_MAX || (f.header & 0x7f) || (f.class_revision >> 8) != 0x060000 ||
        f.ambiguous_capabilities)
        return false;
    for (auto bar : f.bars)
        if (bar)
            return false;
    uint32_t control;
    return boot_config.read(boot_config.context, f.address, 4, 4, control) &&
           control != UINT32_MAX && !(control & ((1u << 20) | 7));
}

bool root_function(const pci::Function& f, Scope& source) {
    if (f.parent != SIZE_MAX || (f.header & 0x7f) || !fabric(f))
        return false;
    // An excluded host function gets no DMA domain. If multiple units share
    // its segment, only the remapper's own PCI function identifies an owner.
    bool found = false;
    const auto& table = acpi::platform().io.ivrs;
    for (size_t i = 0; i < table.count; ++i) {
        Scope unit;
        if (!identify_amd_unit(table, i, boot_config, unit) || unit.segment != f.address.segment)
            continue;
        if ((f.class_revision >> 8) == 0x080600 && unit.unit_id != rid(f))
            continue;
        if (found && !same_unit(unit, source))
            return false;
        source = unit;
        found = true;
    }
    if (!found)
        return false;
    source.requester = rid(f);
    return true;
}

bool special_source(const Scope& scope, uint8_t, uint16_t, uint8_t flags) {
    // Engine installs IVHD INIT/EINT/NMI, system management and LINT bits
    // on the resolved requester's DTE. Bit 3 is reserved.
    return scope.vendor == Vendor::amd && !(flags & 8);
}

// The transport programs a 64-bit MSI address. Controllers with another
// interrupt interface can be retired without offering them to the transport.
bool enrollable(const pci::Function& f, pci::Config config) {
    const auto msi = f.capabilities[pci::msi];
    uint32_t control;
    return xhci_controller(f) && !f.ambiguous_capabilities && msi &&
           config.read(config.context, f.address, msi + 2, 2, control) && control != UINT16_MAX &&
           (control & 128);
}

// Linux AMD-Vi early_enable_iommu() programs remapper state independently
// of ISA bridge configuration. Keep the bridge outside assignable domains.
bool isa_bridge(const pci::Function& f) {
    return !(f.header & 0x7f) && (f.class_revision >> 8) == 0x060100;
}

bool storage_controller(const pci::Function& f) {
    const auto interface = f.class_revision >> 8;
    return !(f.header & 0x7f) && (interface == 0x010601 || interface == 0x010802);
}

// Review effective enable bits. Presence of ATS or PASID by itself does not
// mean the function can submit translated or process-tagged transactions.
bool review(void* ctx, const pci::Function& f, const Scope& scope, const ReservedMemory*,
            size_t n) {
    auto& config = *static_cast<pci::Config*>(ctx);
    if (n || f.ambiguous_capabilities || f.address.segment != scope.segment ||
        scope.vendor != Vendor::amd || scope.requester != rid(f))
        return false;

    struct Control {
        pci::Capability cap;
        unsigned at, mask;
    };

    constexpr Control controls[] = {{pci::ats, 6, 0x8000},
                                    {pci::pri, 4, 1},
                                    {pci::pasid, 6, 1},
                                    {pci::sriov, 8, 1},
                                    {pci::ari, 6, 3}};
    uint32_t value;
    for (auto c : controls)
        if (auto cap = f.capabilities[c.cap]) {
            if (!config.read(config.context, f.address, cap + c.at, 2, value) ||
                value == UINT16_MAX || (value & c.mask)) {
                KLOG(error, "handoff", "RID=%x PCI extension at %x enabled or unreadable",
                     uint64_t(rid(f)), uint64_t(cap));
                return false;
            }
        }
    if (!config.read(config.context, f.address, 4, 2, value) || value == UINT16_MAX)
        return false;
    const auto& inventory = pci::platform_inventory();
    const auto& fb = memory::boot_information().framebuffer();
    return !(value & 4) || fabric(f) || isa_bridge(f) || xhci_controller(f) ||
           storage_controller(f) ||
           ((value & 2) && pci::firmware_display_aperture(inventory, &f - inventory.functions.data,
                                                          fb.address, fb.bytes));
}

bool quiet_platform(void*, const Scope& scope) {
    const auto& platform = acpi::platform();
    uint16_t source;
    uint8_t flags;
    for (size_t i = 0; i < platform.hpet_count; ++i) {
        const auto& hpet = platform.hpets[i];
        const auto& regs = hpet.registers;
        auto route =
            inspect_amd_special(platform.io, scope, AmdSpecial::hpet, hpet.number, source, flags);
        if (route == ScopeError::absent)
            continue; // The read-only plan found the owner on another unit.
        if (route != ScopeError::none || flags || regs.space || regs.offset || !regs.address ||
            (regs.address & 4095))
            return false;
        auto map = memory::map_device({regs.address}, 1);
        if (!map.base)
            return false;
        device::ControllerStop result;
        const bool stopped =
            device::stop_hpet_interrupts(device::mapped_controller(map.base, 4096), result);
        if (!memory::unmap_device(map) || !stopped)
            return false;
    }
    return true;
}

bool stop_storage(size_t index, const pci::Function& f, pci::Config config) {
    const bool sata = (f.class_revision >> 8) == 0x010601;
    const unsigned bar = sata ? 5 : 0;
    const auto& catalog = pci::platform_catalog();
    uint64_t base;
    uint32_t raw, command;
    if (!pci::verify_catalog_path(catalog, pci::platform_inventory(), config, catalog.epoch,
                                  index + 1) ||
        !pci::assigned_memory_bar(f, bar, base) ||
        !config.read(config.context, f.address, 4, 2, command) || command == UINT16_MAX ||
        !(command & 2) || !config.read(config.context, f.address, 0x10 + bar * 4, 4, raw) ||
        raw != f.bars[bar] ||
        ((raw & 7) == 4 && (!config.read(config.context, f.address, 0x14 + bar * 4, 4, raw) ||
                            raw != f.bars[bar + 1])))
        return false;

    // NVMe retirement uses only CAP through CSTS. AHCI exposes its port
    // register blocks through PI. Claim the global registers before reading
    // PI, then extend the claim before touching port registers.
    unsigned bytes = sata ? 0x100 : 0x20;
    auto claim = [&](unsigned first, unsigned end) {
        device::ResourceToken token;
        return base <= UINT64_MAX - end &&
               pci::reserve_platform_resource(index, device::SpaceKind::memory,
                                              {base + first, base + end}, index + 2, token);
    };
    const unsigned offset = base & 4095;
    auto map_registers = [&](unsigned length) {
        return memory::map_device({base - offset}, (offset + length + 4095) / 4096);
    };
    if (!claim(0, bytes))
        return false;
    if (sata) {
        auto header = map_registers(bytes);
        if (!header.base)
            return false;
        const uint32_t ports =
            *reinterpret_cast<volatile uint32_t*>(uintptr_t(header.base) + offset + 0x0c);
        if (!memory::unmap_device(header))
            return false;
        if (ports) {
            const unsigned end = ahci::port_register_bytes(ports);
            if (!claim(bytes, end))
                return false;
            bytes = end;
        }
    }
    auto map = map_registers(bytes);
    if (!map.base)
        return false;
    device::ControllerStop result;
    auto io = device::mapped_controller(static_cast<char*>(map.base) + offset, bytes);
    const bool stopped = sata ? device::stop_ahci(io, result) : device::stop_nvme(io, result);
    KLOG(info, "handoff", "storage RID=%x stopped=%u error=%u status=%x", uint64_t(rid(f)),
         uint64_t(stopped), uint64_t(result.error), uint64_t(result.last_status));
    return memory::unmap_device(map) && stopped;
}

bool quiet_function(void* ctx, size_t index, const pci::Function& f, const Scope& planned) {
    auto& config = *static_cast<pci::Config*>(ctx);
    if (isa_bridge(f))
        return true; // No driver takeover or PCI configuration writes.
    if (xhci_controller(f)) {
        auto reason = stop_endpoint(index, config, planned);
        if (reason)
            KLOG(error, "handoff", "USB RID=%x refused: %s", uint64_t(rid(f)), reason);
        return !reason;
    }
    const auto& fw = acpi::platform().io;
    const auto* ecam = pci::ecam_for_bus(fw.ecam, fw.ecam_count, f.address.segment, f.address.bus);
    uint64_t base;
    bool transferred;
    if (!ecam || !pci::ecam_address(*ecam, f.address, 0, 4, base) ||
        !acpi::handoff_pci_configuration(f.address, index + 2, transferred))
        return false;
    auto mapped = memory::map_device({base}, 1);
    if (!mapped.base)
        return false;
    auto word = [&](unsigned at)->volatile uint16_t& {
        return *reinterpret_cast<volatile uint16_t*>(uintptr_t(mapped.base) + at);
    };
    auto update = [&](unsigned at, unsigned clear, unsigned set) {
        auto& reg = word(at);
        uint16_t before = reg, after = (before & ~clear) | set;
        if (before == UINT16_MAX)
            return false;
        if (before != after)
            reg = after;
        const uint16_t observed = reg;
        if (observed != after)
            KLOG(error, "handoff", "RID=%x cfg[%x] old=%x requested=%x observed=%x",
                 uint64_t(rid(f)), uint64_t(at), uint64_t(before), uint64_t(after),
                 uint64_t(observed));
        return observed == after;
    };
    bool okay = true;
    if (auto cap = f.capabilities[pci::msi])
        okay = update(cap + 2, 1, 0);
    if (auto cap = f.capabilities[pci::msix])
        okay = okay && update(cap + 2, 0x8000, 0x4000);
    uint32_t pin;
    okay = okay && config.read(config.context, f.address, 0x3d, 1, pin) && pin <= 4 &&
           (!pin || update(4, 0, 0x400));
    if (okay && !fabric(f)) {
        if ((word(4) & 4) && storage_controller(f))
            okay = stop_storage(index, f, config);
        // Leave firmware display programming intact. PCI containment stops
        // outbound transactions; the unit gives the function no DMA mappings.
        okay = okay && update(4, 4, 0);
        if (auto cap = f.capabilities[pci::pcie]) {
            const auto deadline = clock::now() + 1000000000ull;
            while (okay && (word(cap + 10) & 32)) {
                okay = clock::now() < deadline;
                if (okay)
                    thread::sleep_until(clock::now() + 100000);
            }
        }
    }
    return memory::unmap_device(mapped) && okay;
}
}

bool plan_amd_usb(TakeoverPlan& plan, pci::Config config) {
    boot_config = config;
    const auto& fw = acpi::platform().io;
    if (!memory::boot_information().efi() || !fw.ivrs.understood || fw.dmar.length ||
        pci::platform_discovery().state != pci::DiscoveryState::complete ||
        !pci::platform_resources().ready())
        return false;
    const auto& inventory = pci::platform_inventory();
    size_t boot = inventory.count;
    for (size_t i = 0; i < inventory.count; ++i) {
        if (enrollable(inventory.functions[i], config)) {
            boot = i;
            break;
        }
    }
    if (boot == inventory.count) {
        KLOG(error, "handoff", "no supported boot xHC enumerated");
        return false;
    }
    if (!plan.prepare_physical(
            acpi::platform().io, pci::platform_discovery(), pci::platform_catalog(), config,
            {&boot_config, review,
             [](void*, const pci::Function& f) { return isa_bridge(f) || fabric(f); },
             root_function, special_source, isa_bridge}) ||
        !plan.count()) {
        KLOG(error, "handoff", "whole-unit planning refused RID=%x scope-error=%u",
             uint64_t(plan.failed_at() < inventory.count
                          ? rid(inventory.functions[plan.failed_at()])
                          : UINT32_MAX),
             uint64_t(plan.scope_error()));
        return false;
    }
    // Every described remapper and platform interrupt source must have an
    // owner before the first stop. IVHD legacy/extended records may coincide.
    for (size_t i = 0; i < fw.ivrs.count; ++i) {
        Scope unit;
        if (!identify_amd_unit(fw.ivrs, i, config, unit))
            return false;
        bool found = false;
        for (size_t u = 0; u < plan.count(); ++u)
            found |= same_unit(unit, plan.unit(u)->scope);
        if (!found)
            return false;
    }
    // Verify the reverse direction too: every planned register bank must come
    // from a live IVHD PCI capability before even a read-only MMIO mapping.
    for (size_t u = 0; u < plan.count(); ++u) {
        const auto& planned = *plan.unit(u);
        bool found = false;
        for (size_t i = 0; i < fw.ivrs.count; ++i) {
            Scope unit;
            found |= identify_amd_unit(fw.ivrs, i, config, unit) && same_unit(unit, planned.scope);
        }
        if (!found || planned.state != TakeoverState::planned || !cold_unit(planned.scope))
            return false;
    }
    const auto has_owner = [&](AmdSpecial type, uint8_t id) {
        unsigned owners = 0;
        for (size_t u = 0; u < plan.count(); ++u) {
            const auto& unit = plan.unit(u)->scope;
            uint16_t source;
            uint8_t flags;
            auto route = inspect_amd_special(fw, unit, type, id, source, flags);
            if (route == ScopeError::absent)
                continue;
            if (route != ScopeError::none ||
                (type == AmdSpecial::hpet ? flags != 0 : !special_source(unit, id, source, flags)))
                return false;
            ++owners;
        }
        return owners == 1;
    };
    const auto& platform = acpi::platform();
    if (!preflight_interrupt_routes(plan))
        return false;
    for (size_t i = 0; i < platform.hpet_count; ++i)
        if (!has_owner(AmdSpecial::hpet, platform.hpets[i].number))
            return false;
    return true;
}

bool retire_amd_usb(TakeoverPlan& plan, pci::Config config) {
    const auto& inventory = pci::platform_inventory();
    if (!acpi::pause_runtime_delivery())
        return false;
    KLOG(info, "handoff", "PCI review complete; quiescing firmware sources");
    for (size_t u = 0; u < plan.count(); ++u) {
        if (!plan.quiesce(u, {&config, quiet_platform, quiet_function})) {
            KLOG(error, "handoff", "whole-unit quiescence failed; last PCI index=%u RID=%x",
                 uint64_t(plan.failed_at()),
                 uint64_t(plan.failed_at() < inventory.count
                              ? rid(inventory.functions[plan.failed_at()])
                              : UINT32_MAX));
            return false;
        }
    }
    return true;
}

}

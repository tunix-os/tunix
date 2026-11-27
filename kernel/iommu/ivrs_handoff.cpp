#include <kernel/iommu_platform.hpp>
#if TUNIX_HARDWARE_SURVEY
#include <kernel/acpi_runtime.hpp>
#include <kernel/amd_iommu_control.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/drivers/handoff.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/usb/xhci_retirement.hpp>
#include <tunix/crypto/sha256.hpp>

namespace kernel::iommu {
namespace {
constexpr pci::Address unit{0, 0, 0, 2};

struct UsbProfile {
    pci::Address address, bridge;
    uint16_t device, bridge_device;
    uint32_t class_revision, subsystem, base, bytes, table, pba;
    uint16_t msi, msix, pm, pcie;
    bool sole_child;
};

constexpr UsbProfile storage{{0, 13, 0, 0}, {0, 3, 12, 0}, 0x43f7, 0x43f5, 0x0c033001,
                             0x11421b21,    0xf6b00000,    32768,  0x2000, 0x2080,
                             0x50,          0x68,          0x78,   0x80,   true};

constexpr UsbProfile integrated(unsigned bus, unsigned fn, unsigned parent_fn, unsigned id,
                                unsigned base) {
    return {{0, uint8_t(bus), 0, uint8_t(fn)},
            {0, 0, 8, uint8_t(parent_fn)},
            uint16_t(id),
            0x14dd,
            0x0c033000,
            0x50071458,
            base,
            1u << 20,
            0xfe000,
            0xff000,
            0xa0,
            0xc0,
            0x50,
            0x64,
            false};
}

constexpr UsbProfile peers[]{integrated(16, 3, 1, 0x15b6, 0xf6500000),
                             integrated(16, 4, 1, 0x15b7, 0xf6400000),
                             integrated(17, 0, 3, 0x15b8, 0xf6d00000)};

constexpr uint64_t amd_base = 0xf7600000;
constexpr uint16_t requester = 0x0d00;

bool cold_unit(pci::Config config) {
    auto matches = [&](uint16_t at, uint32_t expected) {
        uint32_t value;
        return config.read(config.context, unit, at, 4, value) && value == expected;
    };
    if (!matches(0, 0x14d91022) || !matches(0x44, amd_base | 1) || !matches(0x48, 0))
        return false;
    auto mapping = memory::map_device({amd_base}, 3, memory::Access::read_only);
    if (!mapping.base)
        return false;
    auto* regs = static_cast<const volatile uint64_t*>(mapping.base);
    const auto control = regs[0x18 / 8], table = regs[0], status = regs[0x2020 / 8];
    const bool idle = amd_cold_engine(control, status, regs[0x30 / 8]) && regs[0] == table &&
                      regs[0x18 / 8] == control && regs[0x2020 / 8] == status;
    KLOG(info, "handoff", "F34 AMD-Vi control=%x status=%x stable-idle=%u", control, status,
         uint64_t(idle));
    if (!memory::unmap_device(mapping))
        debug::panic("handoff", "AMD-Vi preflight mapping retirement failed");
    return idle;
}

// The Linux survey identifies the BARs, but only the post-GRUB state tells us
// which other firmware controllers must drain before switching the whole unit.
void sample_peers(pci::Config config) {
    struct Peer {
        pci::Address bdf;
        uint16_t vendor, device;
        uint32_t bar;
        bool nvme;
    };

    constexpr Peer peers[]{
        {{0, 15, 0, 0}, 0x15b7, 0x5017, 0xf6e00000, true},
        {{0, 16, 0, 3}, 0x1022, 0x15b6, 0xf6500000, false},
        {{0, 16, 0, 4}, 0x1022, 0x15b7, 0xf6400000, false},
        {{0, 17, 0, 0}, 0x1022, 0x15b8, 0xf6d00000, false},
    };
    for (const auto& p : peers) {
        uint32_t id, low, high, command;
        if (!config.read(config.context, p.bdf, 0, 4, id) ||
            id != (uint32_t(p.device) << 16 | p.vendor) ||
            !config.read(config.context, p.bdf, 4, 2, command) || !(command & 2) ||
            !config.read(config.context, p.bdf, 0x10, 4, low) || low != (p.bar | 4) ||
            !config.read(config.context, p.bdf, 0x14, 4, high) || high)
            continue;
        auto map = memory::map_device({p.bar}, 1, memory::Access::read_only);
        if (!map.base)
            continue;
        const auto* regs = static_cast<const volatile uint32_t*>(map.base);
        if (p.nvme) {
            KLOG(info, "handoff", "F34 NVMe PCIcmd=%x CC=%x CSTS=%x", uint64_t(command),
                 uint64_t(regs[0x14 / 4]), uint64_t(regs[0x1c / 4]));
        } else {
            const auto header = regs[0], op = header & 255;
            if (op >= 0x20 && !(op & 3) && (header >> 16) >= 0x100 && (header >> 16) <= 0x120)
                KLOG(info, "handoff", "F34 xHCI %x:00.%u PCIcmd=%x USBCMD=%x USBSTS=%x",
                     uint64_t(p.bdf.bus), uint64_t(p.bdf.function), uint64_t(command),
                     uint64_t(regs[op / 4]), uint64_t(regs[op / 4 + 1]));
        }
        if (!memory::unmap_device(map))
            debug::panic("handoff", "peer observation mapping retirement failed");
    }
    const auto& fb = memory::boot_information().framebuffer();
    uint32_t id, low, high, cmd;
    constexpr pci::Address gpu{0, 16, 0, 0};
    if (config.read(config.context, gpu, 0, 4, id) && id == 0x13c01002 &&
        config.read(config.context, gpu, 4, 2, cmd) &&
        config.read(config.context, gpu, 0x10, 4, low) &&
        config.read(config.context, gpu, 0x14, 4, high))
        KLOG(info, "handoff", "F34 Radeon PCIcmd=%x BAR0=%x GOP=%x bytes=%u", uint64_t(cmd),
             (uint64_t(high) << 32) | (low & ~15u), fb.address, fb.bytes);
}

// A null result means firmware retirement and PCIe drain both completed.
const char* stop_endpoint(size_t index, pci::Config config, const UsbProfile& profile) {
    const auto usb = profile.address;
    const auto base = profile.base, bytes = profile.bytes;
    const uint16_t requester = (uint16_t(usb.bus) << 8) | (usb.device << 3) | usb.function;
    const auto& inventory = pci::platform_inventory();
    const auto& catalog = pci::platform_catalog();
    const auto& fw = acpi::platform().io;
    const auto& f = inventory.functions[index];
    if (f.parent >= index || f.vendor != 0x1022 || f.device_id != profile.device ||
        f.class_revision != profile.class_revision || (f.header & 0x7f) ||
        f.ambiguous_capabilities || f.capabilities[pci::msi] != profile.msi ||
        f.capabilities[pci::msix] != profile.msix || f.capabilities[pci::pm] != profile.pm ||
        f.capabilities[pci::pcie] != profile.pcie || f.bars[0] != (base | 4) || f.bars[1] ||
        catalog.count != inventory.count || !catalog.epoch)
        return "identity/capabilities";
    const auto& parent = inventory.functions[f.parent];
    if (!(parent.address == profile.bridge) || parent.vendor != 0x1022 ||
        parent.device_id != profile.bridge_device || parent.secondary != usb.bus ||
        parent.subordinate != usb.bus ||
        !pci::verify_catalog_path(catalog, inventory, config, catalog.epoch, index + 1))
        return "bridge path";
    // A switch reset could affect peers; this path may only claim a dormant
    // function and leaves every upstream register alone. The catalog group
    // remains intact for any later DMA enablement or delegation.
    for (size_t i = 0; i < inventory.count; ++i)
        if (profile.sole_child && i != index && inventory.functions[i].parent == f.parent)
            return "shared downstream bus";
    Scope source{};
    if (resolve(fw, inventory, config, index, source) != ScopeError::none ||
        source.vendor != Vendor::amd || source.requester != requester || source.unit_id != 2 ||
        source.segment || source.registers != amd_base || !cold_unit(config))
        return "AMD-Vi route or active engine";
    auto check = [&](unsigned at, unsigned width, uint32_t mask, uint32_t expected) {
        uint32_t value;
        value = UINT32_MAX;
        const bool matches = config.read(config.context, usb, at, width, value) &&
                             value != ((width == 4) ? UINT32_MAX : UINT16_MAX) &&
                             (value & mask) == expected;
        if (!matches)
            KLOG(warning, "handoff", "F34 RID=%x cfg[%x]=%x mask=%x expected=%x",
                 uint64_t(requester), uint64_t(at), uint64_t(value), uint64_t(mask),
                 uint64_t(expected));
        return matches;
    };
    if (!check(0x2c, 4, UINT32_MAX, profile.subsystem) || !check(0x10, 4, UINT32_MAX, base | 4) ||
        !check(0x14, 4, UINT32_MAX, 0) || !check(4, 2, profile.sole_child ? 3 : 2, 2) ||
        !check(profile.pm + 4, 2, 3, 0) || !check(profile.msix + 2, 2, 0x7ff, 7) ||
        !check(profile.msix + 4, 4, UINT32_MAX, profile.table) ||
        !check(profile.msix + 8, 4, UINT32_MAX, profile.pba))
        return "power/decode/MSI-X layout";
    uint64_t address;
    const auto* ecam = pci::ecam_for_bus(fw.ecam, fw.ecam_count, 0, usb.bus);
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
    if (!device::reserve_ownership({device::SpaceKind::configuration, 0},
                                   {requester, uint64_t(requester) + 1}, index + 2))
        return "PCI configuration ownership";
    pci::ResourceRefusal reason;
    if (!pci::reserve_platform_resource(index, device::SpaceKind::memory,
                                        {base, uint64_t(base) + bytes}, index + 2, token, &reason))
        return reason == pci::ResourceRefusal::ownership ? "USB BAR ownership" : "USB BAR routing";
    return usb::xhci::retire_halted_xhci(address, base, bytes, requester, profile.msi, profile.msix,
                                         profile.pcie, profile.sole_child);
}
}

bool matches_f34_usb_firmware() {
    const auto& table = acpi::platform().io.ivrs;
    if (!table.understood || table.length != 200 || table.count != 2)
        return false;
    // The captured x2APIC F34 IVRS describes the precise unit, requester
    // aliases and special sources used here. This is a quirk selector only.
    constexpr uint8_t digest[] = {0xf4, 0xc5, 0xa2, 0x75, 0xb0, 0x7d, 0x3f, 0xe3, 0x51, 0x30, 0x76,
                                  0xce, 0xf4, 0x50, 0x5a, 0x98, 0x90, 0x32, 0x78, 0x34, 0xd0, 0xcf,
                                  0xd8, 0x5a, 0x23, 0x57, 0x9f, 0x8a, 0x03, 0xf2, 0x0a, 0xb0};
    uint8_t actual[32];
    tunix::crypto::Sha256 hash;
    hash.init();
    hash.update(table.bytes, table.length);
    hash.finish(actual);
    return __builtin_memcmp(digest, actual, sizeof(actual)) == 0;
}

void retire_f34_usb_firmware(pci::Config config) {
    const auto& inventory = pci::platform_inventory();
    if (pci::platform_discovery().state != pci::DiscoveryState::complete)
        return;
    for (size_t i = 0; i < inventory.count; ++i) {
        if (!(inventory.functions[i].address == storage.address))
            continue;
        if (!acpi::pause_runtime_delivery())
            debug::panic("handoff", "F34 ACPI handoff pause failed");
        const auto& fw = acpi::platform().io;
        constexpr Scope scope{Vendor::amd, amd_base, 0, requester, 2, 4};
        uint16_t apic, hpet;
        uint8_t apic_flags, hpet_flags;
        if (inspect_ioapic(fw, scope, 32, apic, apic_flags) == ScopeError::none &&
            inspect_amd_special(fw, scope, AmdSpecial::hpet, 0, hpet, hpet_flags) ==
                ScopeError::none)
            KLOG(info, "handoff", "F34 IRQ sources APIC32=%x flags=%x HPET0=%x flags=%x",
                 uint64_t(apic), uint64_t(apic_flags), uint64_t(hpet), uint64_t(hpet_flags));
        sample_peers(config);
        const char* result = stop_endpoint(i, config, storage);
        KLOG(info, "handoff", "F34 boot USB firmware retirement=%s", result ? result : "complete");
        if (!result) {
            for (const auto& profile : peers) {
                const char* why = "absent";
                for (size_t j = 0; j < inventory.count; ++j) {
                    if (inventory.functions[j].address == profile.address) {
                        why = stop_endpoint(j, config, profile);
                        break;
                    }
                }
                KLOG(info, "handoff", "F34 USB %x:00.%u retirement=%s",
                     uint64_t(profile.address.bus), uint64_t(profile.address.function),
                     why ? why : "complete");
            }
        }
        // Keep this independent of retirement, so a refusal still identifies
        // every enabled endpoint a whole-unit provider would have to account for.
        for (size_t j = 0; j < inventory.count; ++j) {
            const auto& f = inventory.functions[j];
            if ((f.header & 0x7f) != 0 || (f.class_revision >> 24) == 6)
                continue;
            uint32_t command;
            const bool read =
                config.read(config.context, f.address, 4, 2, command) && command != UINT16_MAX;
            if (!read || (command & 4))
                KLOG(info, "handoff", "F34 remaining RID=%x class=%x BME=%s",
                     uint64_t((f.address.bus << 8) | (f.address.device << 3) | f.address.function),
                     uint64_t(f.class_revision >> 8), read ? "enabled" : "unknown");
        }
        if (!acpi::resume_runtime_delivery())
            debug::panic("handoff", "F34 ACPI handoff resume failed");
        KLOG(info, "handoff", "F34 xHCI firmware retirement=%s; platform DMA remains offline",
             result ? result : "complete");
        return;
    }
}
}
#endif

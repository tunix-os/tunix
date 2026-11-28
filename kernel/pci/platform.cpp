#include <kernel/pci_transport.hpp>
#include <kernel/pci_allocation.hpp>
#include <kernel/pci_catalog.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/acpi.hpp>
#include <kernel/acpi_namespace.hpp>
#include <kernel/device_contract.hpp>
#include <kernel/device_admission.hpp>
#include <kernel/console.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/debug.hpp>

extern "C" char kernel_phys_start[], kernel_phys_end[];

namespace kernel::pci {
namespace {
constinit Discovery discovery{};
constinit Inventory scratch{};
constinit Catalog catalog{};

bool aperture_safe(const acpi::Ecam& e) {
    uint64_t begin, end;
    if (!ecam_bounds(e, begin, end)) {
        return false;
    }
    const device::Range window{begin, end};
    const auto& boot = memory::boot_information();
    if (boot.overlaps_module({window.begin, window.end}) ||
        boot.overlaps_framebuffer({window.begin, window.end})) {
        return false;
    }
    for (size_t i = 0; i < boot.region_count(); ++i) {
        uint32_t type;
        const auto r = boot.region(i, type);
        if (type != 2 && window.overlaps({r.begin, r.end})) {
            return false;
        }
    }
    const auto& platform = acpi::platform();
    auto overlaps = [&](uint64_t address, uint64_t bytes) {
        device::Range range;
        return !device::Range::from_size(address, bytes, range) || window.overlaps(range);
    };
    if (overlaps(reinterpret_cast<uintptr_t>(::kernel_phys_start),
                 reinterpret_cast<uintptr_t>(::kernel_phys_end) -
                     reinterpret_cast<uintptr_t>(::kernel_phys_start)) ||
        overlaps(platform.local_apic_address, 4096)) {
        return false;
    }
    for (size_t i = 0; i < platform.io_apic_count; ++i) {
        if (overlaps(platform.io_apics[i].address, 4096)) {
            return false;
        }
    }
    for (size_t i = 0; i < platform.hpet_count; ++i) {
        if (platform.hpets[i].registers.space == 0 &&
            overlaps(platform.hpets[i].registers.address, 4096)) {
            return false;
        }
    }
    if (platform.pm_timer.address && platform.pm_timer.space == 0 &&
        overlaps(platform.pm_timer.address, 4)) {
        return false;
    }
    // Copied DMAR/IVRS records have already passed structural validation.
    auto value = [](const uint8_t* p) {
        uint64_t v = 0;
        for (unsigned i = 0; i < 8; ++i) {
            v |= uint64_t(p[i]) << (8 * i);
        }
        return v;
    };
    const auto& io = platform.io;
    for (size_t i = 0; i < io.dmar.count; ++i) {
        const auto& r = io.dmar.records[i];
        const auto* p = io.dmar.bytes + r.offset;
        if (r.type == 0 && overlaps(value(p + 8), 4096ull << p[5])) {
            return false;
        }
    }
    for (size_t i = 0; i < io.ivrs.count; ++i) {
        const auto& r = io.ivrs.records[i];
        if ((r.type == 0x10 || r.type == 0x11 || r.type == 0x40) &&
            overlaps(value(io.ivrs.bytes + r.offset + 8), 16384)) {
            return false;
        }
    }
    return true;
}

struct PlatformTransport {
    EcamTransport ecam;
    bool legacy, force_legacy;

    static uint16_t size(void* context, Address a) {
        auto& self = *static_cast<PlatformTransport*>(context);
        if (!self.force_legacy &&
            ecam_for_bus(self.ecam.allocations, self.ecam.count, a.segment, a.bus)) {
            return 4096;
        }
        return self.legacy && !a.segment ? 256 : 0;
    }

    static bool read(void* context, Address a, uint16_t offset, unsigned width, uint32_t& value) {
        auto& self = *static_cast<PlatformTransport*>(context);
        switch (size(context, a)) {
        case 4096:
            return EcamTransport::read(&self.ecam, a, offset, width, value);
        case 256:
            return legacy_read(nullptr, a, offset, width, value);
        default:
            return false;
        }
    }
};

}

bool configuration_routes_valid() {
    const auto& io = acpi::platform().io;
    if ((io.mcfg.length && !io.mcfg.understood) || !valid_ecam_layout(io.ecam, io.ecam_count)) {
        KLOG(warning, "pci", "unsupported or invalid ECAM layout; no legacy fallback");
        return false;
    }
    for (size_t i = 0; i < io.ecam_count; ++i) {
        if (!aperture_safe(io.ecam[i])) {
            KLOG(warning, "pci", "ECAM conflicts with platform memory; no legacy fallback");
            return false;
        }
    }
    return true;
}

bool discover_platform() {
    const auto& io = acpi::platform().io;
    const auto& namespace_roots = acpi::namespace_roots();
    discovery.inventory.count = 0;
    discovery.count = 0;
    discovery.state = DiscoveryState::unavailable;
    if (!namespace_roots.count) {
        return false;
    }
    discovery.state = DiscoveryState::failed;
    if (!configuration_routes_valid()) {
        return false;
    }
    if (!allocate_boot_resources()) {
        debug::panic("pci-allocate", "reviewed boot allocation refused; claims retained");
    }
    OwnedArray<Root> roots;
    if (!roots.allocate(namespace_roots.count))
        return false;
    for (size_t i = 0; i < namespace_roots.count; ++i) {
        const auto& r = namespace_roots.roots[i];
        roots[i] = {r.segment, r.first_bus, r.last_bus};
    }
    // AUTO uses mechanism #1 only when MCFG is absent, never to hide broken
    // firmware or fill holes in an advertised ECAM aperture. Explicit legacy is
    // a diagnostic override and still requires firmware-provided roots.
    const bool want_legacy =
        TUNIX_PCI_DISCOVERY == 2 || (TUNIX_PCI_DISCOVERY == 3 && !io.mcfg.length);
    PlatformTransport transport{
        {io.ecam, io.ecam_count}, want_legacy && legacy_available(), TUNIX_PCI_DISCOVERY == 2};
    const Config config{&transport, PlatformTransport::read, 4096, PlatformTransport::size,
                        [](void*, unsigned milliseconds) {
                            return thread::sleep_until(clock::now() + uint64_t(milliseconds) * 1000000);
                        }};
    discover_roots(config, roots.data, namespace_roots.count, discovery, scratch);
    if (!build_catalog(discovery, config, 1, catalog)) {
        KLOG(warning, "pci", "catalog unavailable; no assignment eligibility");
    }
    if (!prepare_platform_resources(config)) {
        KLOG(warning, "pci", "resource tree unavailable nodes=%u; acquisition disabled",
             uint64_t(platform_resources().count()));
    }
    if (!claim_boot_allocations()) {
        debug::panic("pci-allocate", "final catalog/resource publication failed; claims retained");
    }
    if (!transport.ecam.release()) {
        debug::panic("pci", "ECAM mapping retirement failed");
    }
    return discovery.state == DiscoveryState::complete;
}

bool finalize_boot_catalog(Config config) {
    static bool finalized;
    Catalog prepared{};
    if (finalized || device::platform_group_claims().started() ||
        !build_catalog(discovery, config, catalog.epoch, prepared) ||
        prepared.count != catalog.count)
        return false;
    for (size_t i = 0; i < catalog.count; ++i)
        if (!(prepared.records[i].address == catalog.records[i].address))
            return false;
    catalog = static_cast<Catalog&&>(prepared);
    finalized = true;
    return true;
}

const Catalog& platform_catalog() {
    return catalog;
}

const Inventory& platform_inventory() {
    return discovery.inventory;
}

const Discovery& platform_discovery() {
    return discovery;
}
}

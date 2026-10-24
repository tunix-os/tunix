#include <kernel/pci_transport.hpp>
#include <kernel/acpi.hpp>
#include <kernel/acpi_namespace.hpp>
#include <kernel/device_contract.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>

extern "C" char kernel_phys_start[], kernel_phys_end[];

namespace kernel::pci {
namespace {
Inventory inventory;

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
}

bool discover_platform() {
    const auto& io = acpi::platform().io;
    const auto& namespace_roots = acpi::namespace_roots();
    if (!namespace_roots.count || !valid_ecam_layout(io.ecam, io.ecam_count)) {
        KLOG(warning, "pci", "firmware roots unavailable or ECAM layout invalid");
        return false;
    }
    for (size_t i = 0; i < io.ecam_count; ++i) {
        if (!aperture_safe(io.ecam[i])) {
            KLOG(warning, "pci", "ECAM conflicts with platform memory");
            return false;
        }
    }
    Root roots[acpi::NamespaceRoots::capacity];
    for (size_t i = 0; i < namespace_roots.count; ++i) {
        const auto& r = namespace_roots.roots[i];
        roots[i] = {r.segment, r.first_bus, r.last_bus};
        for (unsigned bus = r.first_bus; bus <= r.last_bus; ++bus) {
            if (TUNIX_PCI_DISCOVERY == 2 ? r.segment != 0
                                         : !ecam_for_bus(io.ecam, io.ecam_count, r.segment, bus)) {
                KLOG(warning, "pci", "root configuration access unavailable: %s", r.path);
                return false;
            }
        }
    }
    EcamTransport transport{io.ecam, io.ecam_count};
    const Config config = TUNIX_PCI_DISCOVERY == 2 ? Config{nullptr, legacy_read, 256}
                                                   : Config{&transport, EcamTransport::read, 4096};
    const auto error = discover(config, roots, namespace_roots.count, inventory);
    if (error != Error::none) {
        if (!transport.release()) {
            debug::panic("pci", "ECAM mapping retirement failed");
        }
        KLOG(error, "pci", "read-only discovery failed: %s at %x:%x:%x.%x offset=%x",
             error_string(error), uint64_t(inventory.stopped_at.segment),
             uint64_t(inventory.stopped_at.bus), uint64_t(inventory.stopped_at.device),
             uint64_t(inventory.stopped_at.function), uint64_t(inventory.last_offset));
        return false;
    }
    console::printf("pci: firmware MCFG=%u DMAR=%u IVRS=%u\n", uint64_t(io.ecam_count),
                    uint64_t(io.dmar.count), uint64_t(io.ivrs.count));
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        console::printf("pci: function %x:%x:%x.%x id=%x:%x command=%x parent=%u\n",
                        uint64_t(f.address.segment), uint64_t(f.address.bus),
                        uint64_t(f.address.device), uint64_t(f.address.function),
                        uint64_t(f.vendor), uint64_t(f.device_id), uint64_t(f.command),
                        uint64_t(f.parent));
    }
    console::printf("pci: read-only inventory complete functions=%u transport=%s\n",
                    uint64_t(inventory.count), TUNIX_PCI_DISCOVERY == 2 ? "CF8" : "ECAM");
    if (!transport.release()) {
        debug::panic("pci", "ECAM mapping retirement failed");
    }
    return true;
}

const Inventory& platform_inventory() {
    return inventory;
}
}

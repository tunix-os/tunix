#include <kernel/pci_transport.hpp>
#include <kernel/acpi.hpp>
#include <kernel/acpi_namespace.hpp>
#include <kernel/device_contract.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>

namespace kernel::pci {
namespace {
Inventory inventory;

bool aperture_safe(const acpi::Ecam& e) {
    const device::Range window{e.base + (uint64_t(e.first_bus) << 20),
                               e.base + ((uint64_t(e.last_bus) + 1) << 20)};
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
    // Q35 has a single 256-MiB, 32-bit ECAM window, below fixed APIC/HPET
    // registers. This restriction is intentional: general claims belong to D2.
    return e.segment == 0 && e.first_bus == 0 && e.last_bus == 255 && e.base >= 0x80000000 &&
           !(e.base & 0xfffffff) && window.end <= 0xf0000000;
}
}

bool discover_platform() {
    uint32_t host;
    if (!legacy_read(nullptr, {0, 0, 0, 0}, 0, 4, host) || host != 0x29c08086) {
        KLOG(error, "pci", "explicit Q35 profile requires the Q35 host bridge");
        return false;
    }
    const auto& io = acpi::platform().io;
    if (io.ecam_count != 1 || !aperture_safe(io.ecam[0])) {
        KLOG(error, "pci", "Q35 ECAM aperture missing, conflicting or outside laboratory profile");
        return false;
    }
    EcamTransport transport{io.ecam[0]};
    const Config config = TUNIX_PCI_DISCOVERY == 2 ? Config{nullptr, legacy_read, 256}
                                                   : Config{&transport, EcamTransport::read, 4096};
    Root root{0, 0, 255};
    if (TUNIX_ACPI_NAMESPACE) {
        // The lab transport still owns only Q35 segment zero. Use its AML
        // root when present; other diagnostic roots are not silently scanned
        // through this single-aperture transport.
        bool found = false;
        const auto& roots = acpi::namespace_roots();
        for (size_t i = 0; i < roots.count; ++i) {
            const auto& candidate = roots.roots[i];
            if (candidate.segment == 0 && candidate.first_bus == 0) {
                if (found || candidate.last_bus != 255) {
                    return false;
                }
                root = {candidate.segment, candidate.first_bus, candidate.last_bus};
                found = true;
            }
        }
        if (!found) {
            KLOG(error, "pci", "Q35 laboratory root absent from AML inventory");
            return false;
        }
    }
    const auto error = discover(config, &root, 1, inventory);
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
    console::printf("pci: read-only Q35 inventory complete functions=%u transport=%s\n",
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

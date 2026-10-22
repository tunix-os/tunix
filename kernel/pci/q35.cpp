#include <kernel/pci.hpp>
#include <kernel/pci_laboratory.hpp>
#include <kernel/iommu_laboratory.hpp>
#include <kernel/acpi.hpp>
#include <kernel/acpi_namespace.hpp>
#include <kernel/device_contract.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>

namespace kernel::pci {
namespace {
SpinLock selector_lock;
Inventory inventory;

void out32(uint16_t port, uint32_t value) {
    asm volatile("outl %0,%1" : : "a"(value), "Nd"(port) : "memory");
}

bool legacy_read(void*, Address a, uint16_t offset, unsigned width, uint32_t& value) {
    if (a.segment || !valid_access(a, offset, width, 256)) {
        return false;
    }
    // CF8 is a selector, not device configuration. No CFC writes occur.
    // Preserve it and serialize the entire selector/data transaction.
    LockedIrq guard(selector_lock);
    const uint32_t saved = x86::in32(0xcf8);
    out32(0xcf8, 0x80000000u | (uint32_t(a.bus) << 16) | (uint32_t(a.device) << 11) |
                     (uint32_t(a.function) << 8) | (offset & ~3u));
    const uint16_t port = 0xcfc + (offset & 3);
    if (width == 1) {
        value = x86::in8(port);
    } else if (width == 2) {
        uint16_t v;
        asm volatile("inw %1,%0" : "=a"(v) : "Nd"(port) : "memory");
        value = v;
    } else {
        value = x86::in32(port);
    }
    out32(0xcf8, saved);
    return true;
}

struct Transport {
    const acpi::Ecam& ecam;
    memory::DeviceMapping mapping{};
    uint64_t page = UINT64_MAX;

    bool release() {
        if (mapping.base && !memory::unmap_device(mapping)) {
            return false;
        }
        mapping = {};
        page = UINT64_MAX;
        return true;
    }

    static bool write(void* context, Address a, uint16_t offset, unsigned width, uint32_t value) {
        // Admission is intentionally narrower than a generic config write API.
        if (!((offset == 4 && width == 2 && !(value & 4)) ||
              (offset >= 0x10 && offset <= 0x24 && width == 4))) {
            return false;
        }
        uint32_t ignored;
        if (!read(context, a, offset, width, ignored)) {
            return false;
        }
        auto& self = *static_cast<Transport*>(context);
        const auto address = reinterpret_cast<uintptr_t>(self.mapping.base) + offset;
        if (width == 2) {
            *reinterpret_cast<volatile uint16_t*>(address) = value;
        } else {
            *reinterpret_cast<volatile uint32_t*>(address) = value;
        }
        asm volatile("" : : : "memory");
        return true;
    }

    static bool read(void* context, Address a, uint16_t offset, unsigned width, uint32_t& value) {
        auto& self = *static_cast<Transport*>(context);
        uint64_t physical;
        if (!ecam_address(self.ecam, a, offset, width, physical)) {
            return false;
        }
        const uint64_t page = physical & ~4095ull;
        if (page != self.page) {
            if (!self.release()) {
                return false;
            }
            self.mapping = memory::map_device({page}, 1);
            if (!self.mapping.base) {
                return false;
            }
            self.page = page;
        }
        // One ordinary thread owns this mapping cache. Never hold a spinlock
        // over map/unmap; their page-table retirement may service remote CPUs.
        const auto address = reinterpret_cast<uintptr_t>(self.mapping.base) + (physical & 4095);
        asm volatile("" : : : "memory");
        if (width == 1) {
            value = *reinterpret_cast<const volatile uint8_t*>(address);
        } else if (width == 2) {
            value = *reinterpret_cast<const volatile uint16_t*>(address);
        } else {
            value = *reinterpret_cast<const volatile uint32_t*>(address);
        }
        asm volatile("" : : : "memory");
        return true;
    }
};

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

bool discover_q35() {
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
    if (TUNIX_PCI_RESOURCES && !prepare_q35_resources(io.ecam[0])) {
        KLOG(error, "pci-resource", "root/boot/ECAM resource claims failed");
        return false;
    }
    Transport transport{io.ecam[0]};
    const Config config = TUNIX_PCI_DISCOVERY == 2 ? Config{nullptr, legacy_read, 256}
                                                   : Config{&transport, Transport::read, 4096};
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
    if (TUNIX_PCI_RESOURCES &&
        !acquire_q35_resources({config, Transport::write}, inventory, io.ecam[0])) {
        debug::panic("pci-resource", "laboratory acquisition failed; resources retained");
    }
    if (TUNIX_IOMMU_LAB && !iommu::test_q35(config, inventory, io.ecam[0])) {
        debug::panic("iommu", "laboratory isolation failed; hardware/backing retained");
    }
    if (!transport.release()) {
        debug::panic("pci", "ECAM mapping retirement failed");
    }
    return true;
}
}

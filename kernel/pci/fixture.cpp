#include <kernel/pci_laboratory.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/iommu_laboratory.hpp>
#include <kernel/acpi.hpp>
#include <kernel/debug.hpp>

namespace kernel::pci {
namespace {
bool write(void* context, Address a, uint16_t offset, unsigned width, uint32_t value) {
    // Admission is intentionally narrower than a generic config write API.
    if (!((offset == 4 && width == 2 && !(value & 4)) ||
          (offset >= 0x10 && offset <= 0x24 && width == 4))) {
        return false;
    }
    uint32_t ignored;
    if (!EcamTransport::read(context, a, offset, width, ignored)) {
        return false;
    }
    auto& self = *static_cast<EcamTransport*>(context);
    const auto address = reinterpret_cast<uintptr_t>(self.mapping.base) + offset;
    if (width == 2) {
        *reinterpret_cast<volatile uint16_t*>(address) = value;
    } else {
        *reinterpret_cast<volatile uint32_t*>(address) = value;
    }
    asm volatile("" : : : "memory");
    return true;
}

}

bool run_resource_laboratory(const Inventory& inventory) {
    if (platform_discovery().state != DiscoveryState::complete) {
        return false;
    }
    const auto& io = acpi::platform().io;
    if (!io.ecam_count || !inventory.count || !platform_resources().ready())
        return false;
    // The transport routes each BDF through copied MCFG allocations. Only the
    // explicit IOMMU laboratory still requires its single-unit fixture topology.
    EcamTransport transport{io.ecam, io.ecam_count};
    const Config config{&transport, EcamTransport::read, 4096};
    if (!acquire_fixture_resources({config, write}, inventory, io.ecam[0])) {
        debug::panic("pci-resource", "laboratory acquisition failed; resources retained");
    }
    if (TUNIX_IOMMU_LAB &&
        (io.ecam_count != 1 || !iommu::test_q35(config, inventory, io.ecam[0]))) {
        debug::panic("iommu", "laboratory isolation failed; hardware/backing retained");
    }
    if (!transport.release()) {
        debug::panic("pci", "laboratory mapping retirement failed");
    }
    return true;
}
}

#pragma once
#include <kernel/pci.hpp>

namespace kernel::iommu {
enum class Vendor { intel, amd };
enum class ScopeError { none, absent, unsupported, ambiguous, topology, reserved };

struct Scope {
    Vendor vendor;
    uint64_t registers;
    uint16_t segment, requester, unit_id;
    uint8_t register_pages;
};

// Pure resolution over validated copied tables and inventory. Unknown firmware,
// reserved-memory requirements and inconsistent aliases refuse authority.
ScopeError resolve_ioapic(const acpi::IoFirmware&, const Scope& unit, uint8_t id,
                          uint16_t& requester);
ScopeError resolve(const acpi::IoFirmware&, const pci::Inventory&, pci::Config, size_t function,
                   Scope&);
}

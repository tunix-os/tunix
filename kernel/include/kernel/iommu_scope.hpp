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
struct ReservedMemory {
    uint64_t begin, end; // Half-open, page-aligned, nonempty physical extent.
};
// Observational routing for physical handoff planning. Unlike resolve(), this
// returns explicit reserved-memory obligations. It NEVER makes a TakeoverPlan
// ready or authorizes DMA. Caller must retain/validate every returned extent;
// ordinary resolve() continues to reject RMRR firmware globally.
ScopeError inspect_intel_route(const acpi::IoFirmware&, const pci::Inventory&, pci::Config,
                               size_t function, Scope&, ReservedMemory*, size_t capacity,
                               size_t& count);
enum class AmdSpecial : uint8_t { ioapic = 1, hpet = 2 };
/// IVHD handles are local to the special-device variety. Equal source IDs
/// describe one hardware DTE, including when the two entries specify different flags.
ScopeError inspect_amd_special(const acpi::IoFirmware&, const Scope&, AmdSpecial, uint8_t handle,
                               uint16_t& requester, uint8_t& settings);
/// Decode source identity and firmware special-transaction settings without granting them.
ScopeError inspect_ioapic(const acpi::IoFirmware&, const Scope&, uint8_t id,
                          uint16_t& requester, uint8_t& settings);
ScopeError resolve_ioapic(const acpi::IoFirmware&, const Scope& unit, uint8_t id,
                          uint16_t& requester);
ScopeError resolve(const acpi::IoFirmware&, const pci::Inventory&, pci::Config, size_t function,
                   Scope&);
}

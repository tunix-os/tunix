#pragma once
#include <kernel/io_firmware.hpp>

namespace kernel::pci {
struct Address {
    uint16_t segment;
    uint8_t bus, device, function;
    bool operator==(const Address&) const = default;
};

// The transport deliberately has no write operation. Calls are synchronous;
// callbacks own serialization and return false for inaccessible configuration.
struct Config {
    void* context;
    bool (*read)(void*, Address, uint16_t offset, unsigned width, uint32_t&);
    uint16_t bytes; // 256 for CF8/CFC, 4096 for ECAM.
};

struct Root {
    uint16_t segment;
    uint8_t bus, last_bus;
};
enum class Error { none, malformed, inaccessible, limit, topology };

enum Capability : unsigned { pm, msi, msix, pcie, acs, ari, ats, pasid, pri, sriov, count };

struct Function {
    Address address;
    uint16_t vendor, device_id, command, parent;
    uint32_t class_revision, bars[6];         // Assigned values only; extents are unknown.
    uint16_t capabilities[Capability::count]; // Zero when absent or ambiguous.
    uint16_t ambiguous_capabilities;
    uint8_t header, secondary, subordinate;
    bool diagnostic_only; // Includes unknown capabilities or unsupported topology.
};

struct Inventory {
    static constexpr size_t capacity = 512;
    Function functions[capacity];
    size_t count;
    Address stopped_at; // Last attempted read, retained on failure for diagnostics.
    uint16_t last_offset;
};

bool valid_access(Address address, uint16_t offset, unsigned width, unsigned limit);
bool ecam_address(const acpi::Ecam& allocation, Address address, uint16_t offset, unsigned width,
                  uint64_t& physical);
// Explicit root providers only; MCFG is not a root provider. One caller owns
// output throughout discovery. On failure count=0; no partial inventory publishes.
Error discover(Config config, const Root* roots, size_t count, Inventory& output);
const char* error_string(Error error);
// Opt-in Q35 laboratory adapter. No physical-platform fallback or assignment.
bool discover_platform();
const Inventory& platform_inventory();
}

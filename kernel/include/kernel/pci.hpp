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
    // Optional per-function access limit: 0 means unavailable. Never grants writes.
    uint16_t (*size)(void*, Address) = nullptr;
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

enum class DiscoveryState { disabled, unavailable, unsupported, failed, complete, partial };

struct RootResult {
    Root root;
    DiscoveryState state;
    Error error;
    Address stopped_at;
    uint16_t last_offset;
    size_t first, count;
    uint8_t access; // Bit 0: CF8, bit 1: ECAM, computed from supported routes.
};

struct Discovery {
    static constexpr size_t max_roots = 32;
    Inventory inventory;
    RootResult roots[max_roots];
    size_t count;
    DiscoveryState state;
};

// Publish only complete individual roots. Scratch is caller-owned, never aliased
// with output. A partial snapshot is diagnostic and cannot authorize activation.
void discover_roots(Config, const Root*, size_t, Discovery&, Inventory& scratch);
const char* discovery_state_string(DiscoveryState);
const Discovery& platform_discovery();
void print_platform_summary();

bool valid_access(Address address, uint16_t offset, unsigned width, unsigned limit);
bool ecam_address(const acpi::Ecam& allocation, Address address, uint16_t offset, unsigned width,
                  uint64_t& physical);
// Pure routing over copied MCFG allocations. Ambiguous matches are never usable.
bool ecam_bounds(const acpi::Ecam&, uint64_t& begin, uint64_t& end);
const acpi::Ecam* ecam_for_bus(const acpi::Ecam*, size_t, uint16_t segment, uint8_t bus);
bool valid_ecam_layout(const acpi::Ecam*, size_t);
// Classify an AML SystemMemory extent without touching hardware. Only one
// complete function may be routed; partial overlaps never fall back to RAM.
enum class EcamRegion { memory, configuration, invalid };
EcamRegion decode_ecam_region(const acpi::Ecam*, size_t, uint64_t physical,
                             uint64_t bytes, Address&, uint16_t& offset);
// Explicit root providers only; MCFG is not a root provider. One caller owns
// output throughout discovery. On failure count=0; no partial inventory publishes.
Error discover(Config config, const Root* roots, size_t count, Inventory& output);
const char* error_string(Error error);
// Firmware-driven read-only boot discovery. No assignment authority.
bool discover_platform();
const Inventory& platform_inventory();
}

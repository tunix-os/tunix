// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/io_firmware.hpp>
#include <kernel/owned_array.hpp>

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
    /// Sleep between Configuration Request Retry completions, outside config access.
    bool (*retry_delay_ms)(void*, unsigned) = nullptr;
};

struct Root {
    uint16_t segment;
    uint8_t bus, last_bus;
};
enum class Error { none, malformed, inaccessible, limit, topology };

enum Capability : unsigned { pm, msi, msix, pcie, acs, ari, ats, pasid, pri, sriov, count };

struct Function {
    Address address;
    uint16_t vendor, device_id, command;
    size_t parent; ///< Inventory index of the parent bridge, or SIZE_MAX on a root bus.
    uint32_t class_revision, bars[6];         // Assigned values only; extents are unknown.
    uint16_t capabilities[Capability::count]; // Zero when absent or ambiguous.
    uint16_t ambiguous_capabilities;
    uint8_t header, secondary, subordinate;
    bool diagnostic_only; // Includes unknown capabilities or unsupported topology.
};

/** Decode an assigned endpoint memory BAR, including its upper DWORD when
 * present. Reject I/O BARs, reserved encodings and upper-half indices.
 * The address alone says nothing about aperture length or ownership. */
bool assigned_memory_bar(const Function& function, unsigned index, uint64_t& address);

/** Minimum naturally aligned BAR span implied by the driver's mandatory registers
 * and any MSI-X table/PBA on this BAR. Never probes or establishes ownership.
 * The full aperture still requires an authoritative resource or a stopped probe. */
bool bootstrap_bar_span(Config, const Function&, unsigned index, uint64_t mandatory,
                        uint64_t& bytes);

struct Inventory {
    OwnedArray<Function> functions;
    size_t count;
    Address stopped_at; // Last attempted read, retained on failure for diagnostics.
    uint16_t last_offset;
};

/// Check a decoded memory range against other assigned PCI BAR starts. The
/// enclosing resource window and global firmware reservations are checked separately.
bool exclusive_bar_start(const Inventory&, size_t index, unsigned bar, uint64_t base,
                         uint64_t bytes);

/** Match a GOP subrange when an owning adapter has established the complete
 * BAR extent without disrupting active scanout. Aperture alignment alone
 * cannot prove that the firmware address belongs to this device. */
bool firmware_display_in_bar(const Inventory&, size_t index, unsigned bar, uint64_t extent,
                             uint64_t address, uint64_t bytes);

/// Match the boot framebuffer to the start of a decoded, prefetchable display BAR.
/// This identifies a CPU aperture only. It grants no GPU DMA mappings.
bool firmware_display_aperture(const Inventory&, size_t index, uint64_t address, uint64_t bytes);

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
    Inventory inventory;
    OwnedArray<RootResult> roots;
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
EcamRegion decode_ecam_region(const acpi::Ecam*, size_t, uint64_t physical, uint64_t bytes,
                              Address&, uint16_t& offset);
// Explicit root providers only; MCFG is not a root provider. One caller owns
// output throughout discovery. On failure count=0; no partial inventory publishes.
Error discover(Config config, const Root* roots, size_t count, Inventory& output);
const char* error_string(Error error);
// Firmware-driven read-only boot discovery. No assignment authority.
bool discover_platform();
const Inventory& platform_inventory();
}

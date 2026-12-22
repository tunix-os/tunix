// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci.hpp>

namespace kernel::pci {
// Observations and obligations, never a grant. IDs belong to one immutable epoch.
enum Obligation : uint32_t {
    firmware_handoff = 1u << 0,
    resource_claims = 1u << 1,
    dma_isolation = 1u << 2,
    service_policy = 1u << 3,
    incomplete_inventory = 1u << 4,
    diagnostic_function = 1u << 5,
    unsupported_extension = 1u << 6,
    bridge_management = 1u << 7
};

struct CatalogRecord {
    Address address{};
    uint32_t group = 0;
    uint16_t requester = 0;
    size_t root = 0, reset_bridge = SIZE_MAX;
    uint16_t acs_supported = 0, acs_enabled = 0, link_status = 0;
    uint32_t obligations = 0;
    uint8_t pcie_type = 0xff;
    bool flr_advertised = false, isolates_downstream = false;
};

struct Catalog {
    uint64_t epoch = 0;
    OwnedArray<CatalogRecord> records;
    size_t count = 0, groups = 0;
    const CatalogRecord* lookup(uint64_t expected_epoch, uint64_t id) const;
};

// Pure except checked configuration reads. Caller serializes snapshot creation;
// failure publishes epoch/count zero. Does not enable ACS or perform resets.
bool build_catalog(const Discovery&, Config, uint64_t epoch, Catalog&);
// Read-only revalidation of identity, bridge routing and observed PCIe/ACS state
// on the selected function's path. Caller pins the epoch and owns configuration
// against mutation until publication. This check does not establish ownership.
bool verify_catalog_path(const Catalog&, const Inventory&, Config, uint64_t epoch, uint64_t record);
bool reset_affects(const Inventory&, size_t bridge, size_t function);
const Catalog& platform_catalog();
/** Boot-only refresh after retained platform isolation controls change, before
 * any device group registry or userspace reader starts. Identities stay fixed. */
bool finalize_boot_catalog(Config);
}

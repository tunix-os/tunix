// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_catalog.hpp>
#include <kernel/object_index.hpp>

namespace kernel::pci {
namespace {
size_t find(size_t* parents, size_t i) {
    while (parents[i] != i) {
        parents[i] = parents[parents[i]];
        i = parents[i];
    }
    return i;
}

void join(size_t* parents, size_t a, size_t b) {
    a = find(parents, a);
    b = find(parents, b);
    if (a < b)
        parents[b] = a;
    else
        parents[a] = b;
}

}

const CatalogRecord* Catalog::lookup(uint64_t expected_epoch, uint64_t id) const {
    return epoch && epoch == expected_epoch && id && id <= count ? &records[id - 1] : nullptr;
}

bool verify_catalog_path(const Catalog& catalog, const Inventory& inventory, Config config,
                         uint64_t epoch, uint64_t record) {
    if (!config.read || inventory.count > inventory.functions.size ||
        catalog.count > catalog.records.size || catalog.count != inventory.count ||
        !catalog.lookup(epoch, record)) {
        return false;
    }
    size_t index = record - 1;
    for (size_t depth = 0; depth < inventory.count; ++depth) {
        if (index >= inventory.count) {
            return false;
        }
        const auto& f = inventory.functions[index];
        const auto& observed = catalog.records[index];
        uint32_t value;
        if (!(observed.address == f.address) ||
            !config.read(config.context, f.address, 0, 4, value) ||
            value != (uint32_t(f.device_id) << 16 | f.vendor) ||
            !config.read(config.context, f.address, 0x0e, 1, value) || value != f.header) {
            return false;
        }
        if ((f.header & 0x7f) == 1 &&
            (!config.read(config.context, f.address, 0x18, 4, value) ||
             (value & 0xffffff) !=
                 (uint32_t(f.subordinate) << 16 | uint32_t(f.secondary) << 8 | f.address.bus))) {
            return false;
        }
        if (f.capabilities[pcie] &&
            (!config.read(config.context, f.address, f.capabilities[pcie] + 2, 2, value) ||
             ((value >> 4) & 15) != observed.pcie_type)) {
            return false;
        }
        if (f.capabilities[acs] &&
            (!config.read(config.context, f.address, f.capabilities[acs] + 4, 4, value) ||
             value != (uint32_t(observed.acs_enabled) << 16 | observed.acs_supported))) {
            return false;
        }
        if (f.parent == SIZE_MAX) {
            return true;
        }
        if (f.parent >= index) {
            return false;
        }
        index = f.parent;
    }
    return false;
}

bool reset_affects(const Inventory& inventory, size_t bridge, size_t function) {
    if (bridge >= inventory.count || function >= inventory.count ||
        (inventory.functions[bridge].header & 0x7f) != 1)
        return false;
    for (size_t n = 0; n < inventory.count; ++n) {
        function = inventory.functions[function].parent;
        if (function == bridge)
            return true;
        if (function >= inventory.count)
            return false;
    }
    return false;
}

bool build_catalog(const Discovery& discovery, Config config, uint64_t epoch, Catalog& output) {
    output.epoch = output.count = output.groups = 0;
    const auto& inv = discovery.inventory;
    if (!epoch || !config.read || inv.count > inv.functions.size ||
        discovery.count > discovery.roots.size)
        return false;
    OwnedArray<size_t> parents;
    OwnedArray<uint32_t> ids;
    if (!parents.ensure(inv.count) || !ids.ensure(inv.count) || !output.records.ensure(inv.count))
        return false;
    for (size_t i = 0; i < inv.count; ++i) {
        const auto& f = inv.functions[i];
        auto& r = output.records[i];
        r = {};
        r.address = f.address;
        r.requester = (uint16_t(f.address.bus) << 8) | (f.address.device << 3) | f.address.function;
        r.reset_bridge = f.parent;
        r.pcie_type = 0xff;
        r.obligations = firmware_handoff | resource_claims | dma_isolation | service_policy;
        if (discovery.state != DiscoveryState::complete)
            r.obligations |= incomplete_inventory;
        if (f.diagnostic_only || f.ambiguous_capabilities)
            r.obligations |= diagnostic_function;
        if ((f.header & 0x7f) == 1)
            r.obligations |= bridge_management;
        if (f.capabilities[ari] || f.capabilities[sriov] || f.capabilities[ats] ||
            f.capabilities[pri] || f.capabilities[pasid])
            r.obligations |= unsupported_extension;
        unsigned matches = 0;
        for (size_t j = 0; j < discovery.count; ++j) {
            const auto& root = discovery.roots[j];
            if (root.first <= i && i - root.first < root.count &&
                root.state == DiscoveryState::complete && root.root.segment == f.address.segment &&
                root.root.bus <= f.address.bus && f.address.bus <= root.root.last_bus) {
                r.root = j;
                ++matches;
            }
        }
        if (matches != 1 || (f.parent != SIZE_MAX && f.parent >= i))
            return false;
        uint32_t value;
        const auto express = f.capabilities[pcie];
        if (express) {
            if (!config.read(config.context, f.address, express + 2, 2, value))
                return false;
            r.pcie_type = (value >> 4) & 15;
            if (!config.read(config.context, f.address, express + 4, 4, value))
                return false;
            r.flr_advertised = value & (1u << 28);
            if (!config.read(config.context, f.address, express + 18, 2, value))
                return false;
            r.link_status = value;
        }
        if (f.capabilities[acs]) {
            if (!config.read(config.context, f.address, f.capabilities[acs] + 4, 4, value))
                return false;
            r.acs_supported = value;
            r.acs_enabled = value >> 16;
            // Require explicit source validation, translation blocking, request/
            // completion redirect and upstream forwarding. Do not infer controls
            // from capability presence or enable them during observation.
            r.isolates_downstream = (r.pcie_type == 4 || r.pcie_type == 6) &&
                                    (r.acs_supported & r.acs_enabled & 0x1f) == 0x1f &&
                                    !(r.acs_enabled & 0x40);
        }
        parents[i] = i;
    }

    // Index both forms of requester alias. A large independent segment
    // adds two index records per function, without comparing every pair.
    struct Aliases {
        ObjectNode slot, source;
        size_t index;
    };

    OwnedArray<Aliases> aliases;
    if (!aliases.ensure(inv.count))
        return false;
    ObjectIndex slots, sources;
    size_t root_peer = SIZE_MAX;
    for (size_t i = 0; i < inv.count; ++i) {
        const auto& f = inv.functions[i];
        auto& r = output.records[i];
        if (f.parent != SIZE_MAX) {
            const auto& p = inv.functions[f.parent];
            const auto& parent = output.records[f.parent];
            if ((p.header & 0x7f) != 1 || p.address.segment != f.address.segment ||
                parent.root != r.root || f.address.bus != p.secondary ||
                f.address.bus > p.subordinate)
                return false;
            if (!parent.isolates_downstream)
                join(parents.data, i, f.parent);
            size_t ancestor = f.parent;
            while (ancestor != SIZE_MAX) {
                const auto& upstream = output.records[ancestor];
                if (upstream.pcie_type == 7)
                    r.requester = uint16_t(inv.functions[ancestor].secondary) << 8;
                else if (upstream.pcie_type == 0xff)
                    r.requester = upstream.requester;
                ancestor = inv.functions[ancestor].parent;
            }
        }
        auto& entry = aliases[i];
        entry.index = i;
        const auto alias = [&](ObjectIndex& index, ObjectNode& node, uint64_t key) {
            if (auto* other = index.find(key))
                join(parents.data, i, static_cast<Aliases*>(other->object)->index);
            else
                index.insert(node, key, &entry);
        };
        const auto segment = uint64_t(f.address.segment) << 16;
        alias(slots, entry.slot, segment | (f.address.bus << 8) | f.address.device);
        alias(sources, entry.source, segment | r.requester);
        if (f.parent == SIZE_MAX) {
            if (root_peer == SIZE_MAX)
                root_peer = i;
            else
                join(parents.data, i, root_peer);
        }
    }
    for (size_t i = 0; i < inv.count; ++i) {
        const auto parent = find(parents.data, i);
        if (!ids[parent]) {
            if (output.groups == UINT32_MAX)
                return false; // Public group identifiers are 32-bit.
            ids[parent] = ++output.groups;
        }
        output.records[i].group = ids[parent];
    }
    output.count = inv.count;
    output.epoch = epoch;
    return true;
}
}

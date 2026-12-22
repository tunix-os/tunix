// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_intx.hpp>
#include <kernel/owned_array.hpp>
#if TUNIX_ACPI_HARDWARE
#include <kernel/acpi_namespace.hpp>
#include <kernel/acpi_pci_intx.hpp>
#include <kernel/acpi_runtime.hpp>
#include <uacpi/utilities.h>
#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/uacpi.h>

namespace kernel::pci {
namespace {
struct Evaluation {
    bool held = acpi::begin_evaluation();

    ~Evaluation() {
        if (held)
            acpi::end_evaluation();
    }
};

struct Child {
    uint64_t address;
    uacpi_namespace_node* node = nullptr;
    bool invalid = false;
};

uacpi_iteration_decision child(void* pointer, uacpi_namespace_node* node, uacpi_u32) {
    auto& c = *static_cast<Child*>(pointer);
    uint64_t address;
    const auto status = uacpi_eval_simple_integer(node, "_ADR", &address);
    if (status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND)
        c.invalid = true;
    if (status == UACPI_STATUS_OK && address == c.address) {
        if (c.node)
            c.invalid = true;
        c.node = node;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

struct Link {
    uint32_t wanted, ordinal = 0;
    IntxRoute route;
    bool found = false, valid = true;
};

uacpi_iteration_decision resource(void* pointer, uacpi_resource* r) {
    auto& link = *static_cast<Link*>(pointer);
    if (link.ordinal++ != link.wanted)
        return UACPI_ITERATION_DECISION_CONTINUE;
    link.valid = decode_intx_resource(*r, link.route);
    link.found = true;
    return UACPI_ITERATION_DECISION_BREAK;
}

PrtResult table(uacpi_namespace_node* node, Address target, uint8_t pin, IntxRoute& route) {
    uacpi_pci_routing_table* table = nullptr;
    const auto status = uacpi_get_pci_routing_table(node, &table);
    if (status == UACPI_STATUS_NOT_FOUND)
        return PrtResult::absent;
    if (status != UACPI_STATUS_OK)
        return PrtResult::invalid;
    auto result = PrtResult::absent;
    size_t index = 0;
    for (size_t i = 0; i < table->num_entries; ++i) {
        const auto& e = table->entries[i];
        const PrtEntry entry{e.address, e.index, reinterpret_cast<uintptr_t>(e.source), e.pin};
        size_t ignored;
        const auto match = match_prt(&entry, 1, target, pin, ignored);
        if (match == PrtResult::invalid ||
            (match == PrtResult::found && result == PrtResult::found)) {
            result = PrtResult::invalid;
            break;
        }
        if (match == PrtResult::found) {
            result = match;
            index = i;
        }
    }
    if (result == PrtResult::found) {
        const auto& e = table->entries[index];
        if (!e.source) {
            route = {e.index, true};
        } else {
            constexpr const char* link_ids[]{"PNP0C0F", nullptr};
            uint32_t sta;
            Link link{e.index, 0, {}};
            if (!uacpi_device_matches_pnp_id(e.source, link_ids) ||
                uacpi_eval_sta(e.source, &sta) != UACPI_STATUS_OK || (sta & 3) != 3 ||
                uacpi_for_each_device_resource(e.source, "_CRS", resource, &link) !=
                    UACPI_STATUS_OK ||
                !link.valid || !link.found)
                result = PrtResult::invalid;
            else
                route = link.route;
        }
    }
    uacpi_free_pci_routing_table(table);
    return result;
}
}

bool resolve_intx(const Inventory& inventory, Config config, size_t function, IntxRoute& route) {
    Evaluation evaluation;
    if (!evaluation.held || function >= inventory.count || !config.read)
        return false;
    uint32_t pin;
    if (!config.read(config.context, inventory.functions[function].address, 0x3d, 1, pin) || !pin ||
        pin > 4)
        return false;
    --pin;
    // Parent indexes are checked even for callers supplying a diagnostic snapshot.
    OwnedArray<size_t> path;
    size_t depth = 0, current = function;
    while (true) {
        if (current >= inventory.count || depth >= inventory.count || !path.ensure(depth + 1))
            return false;
        for (size_t i = 0; i < depth; ++i)
            if (path[i] == current)
                return false;
        path[depth++] = current;
        if (inventory.functions[current].parent == SIZE_MAX)
            break;
        current = inventory.functions[current].parent;
    }
    const auto top = inventory.functions[current].address;
    uacpi_namespace_node* root = nullptr;
    for (size_t i = 0; i < acpi::namespace_roots().count; ++i) {
        const auto& r = acpi::namespace_roots().roots[i];
        if (r.segment != top.segment || r.first_bus != top.bus)
            continue;
        if (root || uacpi_namespace_node_find(nullptr, r.path.data, &root) != UACPI_STATUS_OK)
            return false;
    }
    if (!root)
        return false;
    // nodes[i] names the parent bus of path[i]. Missing bridge AML falls back to
    // the nearest ancestor _PRT using the PCI-defined slot rotation at each hop.
    OwnedArray<uacpi_namespace_node*> nodes;
    if (!nodes.allocate(depth))
        return false;
    nodes[depth - 1] = root;
    for (size_t i = depth - 1; i; --i) {
        if (!nodes[i])
            continue;
        const auto a = inventory.functions[path[i]].address;
        Child c{uint64_t(a.device) << 16 | a.function};
        if (uacpi_namespace_for_each_child(nodes[i], child, nullptr, UACPI_OBJECT_DEVICE_BIT, 1,
                                           &c) != UACPI_STATUS_OK ||
            c.invalid)
            return false;
        nodes[i - 1] = c.node;
    }
    for (size_t i = 0; i < depth; ++i) {
        const auto a = inventory.functions[path[i]].address;
        if (nodes[i]) {
            const auto result = table(nodes[i], a, pin, route);
            if (result != PrtResult::absent)
                return result == PrtResult::found;
        }
        pin = swizzle_intx(pin, a.device);
    }
    return false;
}
}
#else
namespace kernel::pci {
bool resolve_intx(const Inventory&, Config, size_t, IntxRoute&) {
    return false;
}
}
#endif

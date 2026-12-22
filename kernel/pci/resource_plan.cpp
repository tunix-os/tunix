// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_resource_plan.hpp>

namespace kernel::pci {
using namespace device;
constexpr size_t root_parent = SIZE_MAX;

bool ResourcePlan::claim(Space space, Range range, ClaimKind kind, uint64_t owner, size_t bridge,
                         ResourceToken parent, size_t root) {
    if (!entries_.ensure(used_ + 1)) {
        return false;
    }
    auto* storage = memory::allocate(sizeof(Entry), alignof(Entry));
    if (!storage)
        return false;
    auto& entry = *new (storage) Entry{};
    entry.resource = {space, range, owner, kind};
    const auto error = registry_.claim(entry.node, entry.resource, parent, entry.token);
    if (error != ClaimError::none) {
        entry.~Entry();
        memory::deallocate(storage);
        return false;
    }
    entry.bridge = bridge;
    entry.root = root;
    entries_[used_++] = &entry;
    return true;
}

bool ResourcePlan::enclosing(Space space, Range range, size_t bridge, ResourceToken& token,
                             size_t root) const {
    bool found = false;
    for (size_t i = 0; i < used_; ++i) {
        const auto& entry = *entries_[i];
        if ((root == SIZE_MAX || entry.root == root) && entry.bridge == bridge &&
            entry.resource.kind == ClaimKind::window && entry.resource.space == space &&
            entry.resource.range.contains(range)) {
            if (found) {
                return false;
            }
            token = entry.token;
            found = true;
        }
    }
    return found;
}

bool ResourcePlan::exclude(Space space, Range range) {
    if (range.begin == range.end) {
        return true;
    }
    if (range.begin > range.end) {
        return false;
    }
    // Merge exclusions_ before inserting any leaves, so overlapping boot/ACPI
    // descriptions preserve one kernel owner rather than conflict with itself.
    for (size_t i = 0; i < excluded_;) {
        auto& other = exclusions_[i];
        if (other.space == space && range.begin <= other.range.end &&
            other.range.begin <= range.end) {
            if (other.range.begin < range.begin) {
                range.begin = other.range.begin;
            }
            if (other.range.end > range.end) {
                range.end = other.range.end;
            }
            exclusions_[i] = exclusions_[--excluded_];
            i = 0;
        } else {
            ++i;
        }
    }
    if (!exclusions_.ensure(excluded_ + 1))
        return false;
    exclusions_[excluded_++] = {space, range, 1, ClaimKind::exclusive};
    return true;
}

bool ResourcePlan::publish_exclusions() {
    const size_t windows = used_;
    for (size_t x = 0; x < excluded_; ++x) {
        const auto& blocked = exclusions_[x];
        uint64_t cursor = blocked.range.begin;
        while (cursor < blocked.range.end) {
            uint64_t end = blocked.range.end;
            ResourceToken parent;
            for (size_t i = 0; i < windows; ++i) {
                const auto& entry = *entries_[i];
                if (entry.resource.kind != ClaimKind::window ||
                    entry.resource.space != blocked.space) {
                    continue;
                }
                const auto range = entry.resource.range;
                if (range.begin <= cursor && cursor < range.end) {
                    parent = entry.token;
                    if (range.end < end) {
                        end = range.end;
                    }
                } else if (cursor < range.begin && range.begin < end) {
                    end = range.begin;
                }
            }
            if (!claim(blocked.space, {cursor, end}, ClaimKind::exclusive, 1, root_parent,
                       parent)) {
                return false;
            }
            cursor = end;
        }
    }
    return true;
}

bool ResourcePlan::bridge_windows(Config io, const Function& f, size_t index, size_t root) {
    if (!f.secondary || f.secondary > f.subordinate) {
        return true; // Unconfigured bridge, no route or resource authority.
    }
    const auto add = [&](Space space, Range range) {
        ResourceToken parent;
        return enclosing(space, range, f.parent, parent, root) &&
               claim(space, range, ClaimKind::window, uint64_t(index) + 2, index, parent, root);
    };
    if (!add({SpaceKind::bus, f.address.segment}, {f.secondary, uint64_t(f.subordinate) + 1})) {
        return false;
    }
    uint32_t memory, prefetch, high_base, high_limit, ports, upper;
    if (!io.read(io.context, f.address, 0x20, 4, memory) ||
        !io.read(io.context, f.address, 0x24, 4, prefetch) ||
        !io.read(io.context, f.address, 0x1c, 2, ports)) {
        return false;
    }
    if ((memory & 0x000f000f) || (prefetch & 15) > 1 ||
        (prefetch & 15) != ((prefetch >> 16) & 15) || (ports & 15) > 1 ||
        (ports & 15) != ((ports >> 8) & 15)) {
        return false;
    }
    uint64_t begin = uint64_t(memory & 0xfff0) << 16;
    uint64_t end = uint64_t(memory & 0xfff00000) + 0x100000;
    if (begin < end && !add({SpaceKind::memory, 0}, {begin, end})) {
        return false;
    }
    // Optional bridge windows can be hardwired to zero. Linux probes their
    // writability; this firmware-only planner never writes bridge registers.
    // For an ambiguous zero pair, reserve its entire possible
    // decode range. Other, disjoint assigned BARs can still be claimed.
    const auto optional = [&](SpaceKind kind, uint32_t encoding, Range range) {
        const Space space{kind, 0};
        return encoding ? add(space, range) : exclude(space, range);
    };
    begin = uint64_t(prefetch & 0xfff0) << 16;
    uint64_t last = (prefetch & 0xfff00000) | 0xfffff;
    if (prefetch & 1) {
        if (!io.read(io.context, f.address, 0x28, 4, high_base) ||
            !io.read(io.context, f.address, 0x2c, 4, high_limit))
            return false;
        begin |= uint64_t(high_base) << 32;
        last |= uint64_t(high_limit) << 32;
    }
    if (begin <= last &&
        (last == UINT64_MAX || !optional(SpaceKind::memory, prefetch, {begin, last + 1}))) {
        return false;
    }
    begin = (ports & 0xf0) << 8;
    last = (ports & 0xf000) | 0xfff;
    if (ports & 1) {
        if (!io.read(io.context, f.address, 0x30, 4, upper))
            return false;
        begin |= (upper & 0xffff) << 16;
        last |= upper & 0xffff0000;
    }
    return begin > last || (last < 65536 && optional(SpaceKind::io, ports, {begin, last + 1}));
}

bool ResourcePlan::initialize(const acpi::NamespaceRoots& roots, const Inventory& inventory,
                              Config config, const Resource* exclusions, size_t count) {
    if (used_ || ready_ || !config.read || !roots.count || roots.count > roots.roots.size ||
        inventory.count > inventory.functions.size || (count && !exclusions) ||
        (inventory.count && !roots_.allocate(inventory.count)))
        return false;
    inventory_ = &inventory;
    for (size_t n = 0; n < roots.count; ++n) {
        const auto& root = roots.roots[n];
        if (root.window_count > root.windows.size)
            return false;
        for (size_t i = 0; i < root.window_count; ++i) {
            const auto& w = root.windows[i];
            Space space{static_cast<SpaceKind>(w.space),
                        uint16_t(w.space == acpi::ResourceSpace::bus ? root.segment : 0)};
            if (w.producer) {
                if (!claim(space, w.range, ClaimKind::window, 1, root_parent, {}, n))
                    return false;
            } else if (!exclude(space, w.range))
                return false;
        }
    }
    // Bridge hierarchy is complete before exclusions are split into its deepest
    // containing windows. This allows reserved subranges within nested apertures.
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        size_t root = SIZE_MAX;
        for (size_t n = 0; n < roots.count; ++n) {
            const auto& candidate = roots.roots[n];
            if (candidate.segment == f.address.segment && candidate.first_bus <= f.address.bus &&
                f.address.bus <= candidate.last_bus) {
                if (root != SIZE_MAX)
                    return false;
                root = n;
            }
        }
        roots_[i] = root;
        if (root >= roots.count || f.address.segment != roots.roots[root].segment ||
            (f.parent != SIZE_MAX && (f.parent >= i || roots_[f.parent] != root)))
            return false;
        if ((f.header & 0x7f) == 1 && !bridge_windows(config, f, i, root)) {
            failed_bridge_ = (f.address.bus << 8) | (f.address.device << 3) | f.address.function;
            return false;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        if (!exclude(exclusions[i].space, exclusions[i].range))
            return false;
    }
    if (!publish_exclusions())
        return false;
    ready_ = true;
    return true;
}

bool ResourcePlan::claim_device(size_t index, SpaceKind kind, Range range, uint64_t owner,
                                ResourceToken& output) {
    output = {};
    if (!ready_ || !inventory_ || index >= inventory_->count || owner <= 1 ||
        (kind != SpaceKind::memory && kind != SpaceKind::io))
        return false;
    ResourceToken parent;
    if (!enclosing({kind, 0}, range, inventory_->functions[index].parent, parent, roots_[index]) ||
        !claim({kind, 0}, range, ClaimKind::exclusive, owner, root_parent, parent))
        return false;
    output = entries_[used_ - 1]->token;
    return true;
}

bool ResourcePlan::owns_memory(uint64_t owner, Range range) const {
    if (!ready_ || range.begin >= range.end || owner <= 1)
        return false;
    // Entries are append-only. A bootstrap reader acquires successive pieces
    // in increasing address order before sizing the stopped function.
    auto cursor = range.begin;
    for (size_t i = 0; i < used_; ++i) {
        const auto& r = entries_[i]->resource;
        if (r.owner != owner || r.space.kind != SpaceKind::memory ||
            r.kind != ClaimKind::exclusive || r.range.begin != cursor)
            continue;
        cursor = r.range.end;
        if (cursor >= range.end)
            return cursor == range.end;
    }
    return false;
}

bool ResourcePlan::conflicts(Space space, Range range, size_t bridge) const {
    ResourceToken parent;
    enclosing(space, range, bridge, parent);
    return registry_.check({space, range, UINT64_MAX, ClaimKind::exclusive}, parent) !=
           ClaimError::none;
}
}

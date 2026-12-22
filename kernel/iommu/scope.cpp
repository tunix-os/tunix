// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/iommu_scope.hpp>

namespace kernel::iommu {
namespace {
uint64_t get(const uint8_t* p, unsigned n) {
    uint64_t v = 0;
    for (unsigned i = 0; i < n; ++i) {
        v |= uint64_t(p[i]) << (i * 8);
    }
    return v;
}

uint16_t rid(pci::Address a) {
    return (uint16_t(a.bus) << 8) | (a.device << 3) | a.function;
}

bool ancestor(const pci::Inventory& inv, size_t child, size_t parent) {
    for (size_t steps = 0; child < inv.count && steps < inv.count; ++steps) {
        if (child == parent) {
            return true;
        }
        child = inv.functions[child].parent;
    }
    return false;
}

// Walk each hop rather than treating the last path component as an absolute BDF.
bool path(const pci::Inventory& inv, uint16_t segment, const uint8_t* s, size_t& index,
          bool omit_leaf = false) {
    uint8_t bus = s[5];
    size_t parent = SIZE_MAX;
    const unsigned end = s[1] - (omit_leaf ? 2 : 0);
    for (unsigned p = 6; p < end; p += 2) {
        index = inv.count;
        for (size_t i = 0; i < inv.count; ++i) {
            if (inv.functions[i].address == pci::Address{segment, bus, s[p], s[p + 1]}) {
                index = i;
                break;
            }
        }
        if (index == inv.count || (p != 6 && inv.functions[index].parent != parent)) {
            return false;
        }
        if (p + 2 < s[1]) {
            const auto& f = inv.functions[index];
            if ((f.header & 0x7f) != 1 || !f.secondary || f.secondary > f.subordinate) {
                return false;
            }
            bus = f.secondary;
            parent = index;
        }
    }
    return true;
}

ScopeError intel(const acpi::IoTable& table, const pci::Inventory& inv, size_t target, Scope& out,
                 bool inspect_reserved = false) {
    const auto segment = inv.functions[target].address.segment;
    bool specific = false, fallback = false;
    Scope exact{}, all{};
    for (size_t r = 0; r < table.count; ++r) {
        const auto& record = table.records[r];
        const auto* p = table.bytes + record.offset;
        // Reserved mappings and firmware-managed transactions need a reviewed
        // ownership/handoff policy. No identity mappings are invented here.
        if (record.type == 1) {
            if (inspect_reserved)
                continue; // Observation only; caller separately collects the obligations.
            return ScopeError::reserved;
        }
        if (record.type != 0) {
            return ScopeError::unsupported;
        }
        if (get(p + 6, 2) != segment) {
            continue;
        }
        if (p[5] > 2) {
            return ScopeError::unsupported;
        }
        Scope candidate{
            Vendor::intel, get(p + 8, 8), segment, 0, 0, static_cast<uint8_t>(1u << p[5])};
        if (p[4] & 1) {
            if (fallback) {
                return ScopeError::ambiguous;
            }
            all = candidate;
            fallback = true;
        }
        for (size_t s = 16; s < record.length; s += p[s + 1]) {
            const auto* entry = p + s;
            if (entry[0] == 3 || entry[0] == 4) {
                continue; // Interrupt source scopes are resolved separately.
            }
            if (entry[0] != 1 && entry[0] != 2) {
                return ScopeError::unsupported;
            }
            size_t index = inv.count;
            if (!path(inv, segment, entry, index)) {
                return ScopeError::topology;
            }
            if ((entry[0] == 1 && (inv.functions[index].header & 0x7f) != 0) ||
                (entry[0] == 2 && (inv.functions[index].header & 0x7f) != 1)) {
                return ScopeError::topology;
            }
            if (index == target || (entry[0] == 2 && ancestor(inv, target, index))) {
                if (specific) {
                    return ScopeError::ambiguous;
                }
                specific = true;
                exact = candidate;
            }
        }
    }
    if (!specific && !fallback) {
        return ScopeError::absent;
    }
    out = specific ? exact : all;
    return ScopeError::none;
}

ScopeError amd(const acpi::IoTable& table, const pci::Inventory& inv, size_t target,
               uint16_t source, Scope& out) {
    const auto address = inv.functions[target].address;
    const auto device = rid(address);
    bool matched = false;
    for (size_t r = 0; r < table.count; ++r) {
        const auto& record = table.records[r];
        const auto* p = table.bytes + record.offset;
        if (record.type >= 0x20 && record.type <= 0x22) {
            return ScopeError::reserved;
        }
        if (record.type != 0x10 && record.type != 0x11) {
            return ScopeError::unsupported;
        }
        if (get(p + 16, 2) != address.segment) {
            continue;
        }
        // Prefer the extended descriptor, but require identical scope bytes in
        // a legacy alternative. Conflicting descriptions never select by order.
        if (record.type == 0x10) {
            bool alternative = false;
            for (size_t j = 0; j < table.count; ++j) {
                const auto& other = table.records[j];
                const auto* q = table.bytes + other.offset;
                if (other.type == 0x11 && get(q + 4, 2) == get(p + 4, 2) &&
                    get(q + 16, 2) == address.segment) {
                    if (alternative || get(q + 8, 8) != get(p + 8, 8) ||
                        record.length - 24 != other.length - 40) {
                        return ScopeError::ambiguous;
                    }
                    for (unsigned b = 24; b < record.length; ++b) {
                        if (p[b] != q[b + 16]) {
                            return ScopeError::ambiguous;
                        }
                    }
                    alternative = true;
                }
            }
            if (alternative) {
                continue;
            }
        } else if (get(p + 20, 4) & 1) {
            return ScopeError::unsupported; // HATDis: no DMA translation.
        }
        for (size_t s = record.type == 0x10 ? 24 : 40; s < record.length;) {
            const auto* e = p + s;
            const unsigned type = e[0];
            const size_t size = type < 64 ? 4 : 8;
            if (type == 0 || type == 0x48) {
                s += size;
                continue;
            }
            if (type != 1 && type != 2 && type != 3 && type != 0x42 && type != 0x43) {
                return ScopeError::unsupported;
            }
            uint16_t first = get(e + 1, 2), last = first;
            if (type == 1) {
                first = 0;
                last = UINT16_MAX;
            }
            s += size;
            if (type == 3 || type == 0x43) {
                if (s + 4 > record.length || p[s] != 4) {
                    return ScopeError::unsupported;
                }
                last = get(p + s + 1, 2);
                s += 4;
            }
            if (device < first || device > last) {
                continue;
            }
            if (matched) {
                return ScopeError::ambiguous;
            }
            const uint16_t alias = type == 0x42 || type == 0x43 ? get(e + 5, 2) : device;
            // Firmware alias and actual topology must agree. Flags requesting
            // pass-through of special transactions need a separate policy.
            if (alias != source || e[3]) {
                return ScopeError::unsupported;
            }
            out = {Vendor::amd,
                   get(p + 8, 8),
                   address.segment,
                   alias,
                   static_cast<uint16_t>(get(p + 4, 2)),
                   4,
                   p[1]};
            matched = true;
        }
    }
    return matched ? ScopeError::none : ScopeError::absent;
}
}

static ScopeError resolve_impl(const acpi::IoFirmware& fw, const pci::Inventory& inv,
                               pci::Config config, size_t index, Scope& output,
                               bool inspect_reserved) {
    output = {};
    if (index >= inv.count || !config.read) {
        return ScopeError::topology;
    }
    const auto& f = inv.functions[index];
    uint16_t source = rid(f.address);
    size_t parent = f.parent;
    // Conventional downstream buses share the source of the nearest upstream
    // PCIe-to-PCI bridge (secondary bus:0), or of a conventional bridge itself.
    for (size_t n = 0; parent < inv.count; ++n) {
        if (n >= inv.count) {
            return ScopeError::topology;
        }
        const auto& bridge = inv.functions[parent];
        if ((bridge.header & 0x7f) != 1 || bridge.address.segment != f.address.segment ||
            f.address.bus < bridge.secondary || f.address.bus > bridge.subordinate) {
            return ScopeError::topology;
        }
        const auto cap = bridge.capabilities[pci::pcie];
        if (bridge.ambiguous_capabilities) {
            return ScopeError::unsupported;
        }
        if (cap) {
            uint32_t flags;
            if (!config.read(config.context, bridge.address, cap + 2, 2, flags)) {
                return ScopeError::topology;
            }
            if (((flags >> 4) & 15) == 7) {
                source = uint16_t(bridge.secondary) << 8;
            }
        } else {
            source = rid(bridge.address);
        }
        parent = bridge.parent;
    }
    if (fw.dmar.length && fw.ivrs.length) {
        return ScopeError::ambiguous;
    }
    Scope result{};
    ScopeError error = ScopeError::absent;
    if (fw.dmar.length) {
        error = fw.dmar.understood ? intel(fw.dmar, inv, index, result, inspect_reserved)
                                   : ScopeError::unsupported;
        result.requester = source;
    } else if (fw.ivrs.length) {
        error =
            fw.ivrs.understood ? amd(fw.ivrs, inv, index, source, result) : ScopeError::unsupported;
    }
    if (error == ScopeError::none) {
        output = result;
    }
    return error;
}

ScopeError resolve(const acpi::IoFirmware& fw, const pci::Inventory& inv, pci::Config config,
                   size_t index, Scope& output) {
    return resolve_impl(fw, inv, config, index, output, false);
}

ScopeError inspect_intel_route(const acpi::IoFirmware& fw, const pci::Inventory& inv,
                               pci::Config config, size_t index, Scope& output,
                               ReservedMemory* ranges, size_t capacity, size_t& count) {
    output = {};
    count = 0;
    if (!fw.dmar.length)
        return ScopeError::absent;
    if (capacity && !ranges)
        return ScopeError::unsupported;
    Scope route;
    const auto error = resolve_impl(fw, inv, config, index, route, true);
    if (error != ScopeError::none)
        return error;
    size_t used = 0;
    for (size_t r = 0; r < fw.dmar.count; ++r) {
        const auto& record = fw.dmar.records[r];
        if (record.type != 1)
            continue;
        const auto* p = fw.dmar.bytes + record.offset;
        const auto segment = get(p + 6, 2);
        if (segment != route.segment)
            continue;
        const auto begin = get(p + 8, 8), inclusive_end = get(p + 16, 8);
        if (begin > inclusive_end || inclusive_end == UINT64_MAX || (begin & 4095) ||
            ((inclusive_end + 1) & 4095))
            return ScopeError::unsupported;
        bool needed = false;
        for (size_t offset = 24; offset < record.length; offset += p[offset + 1]) {
            const auto* entry = p + offset;
            if (entry[0] != 1 && entry[0] != 2)
                return ScopeError::unsupported;
            size_t target;
            if (!path(inv, uint16_t(segment), entry, target))
                return ScopeError::topology;
            if ((entry[0] == 1 && (inv.functions[target].header & 0x7f) != 0) ||
                (entry[0] == 2 && (inv.functions[target].header & 0x7f) != 1))
                return ScopeError::topology;
            Scope reserved_route;
            const auto result = resolve_impl(fw, inv, config, target, reserved_route, true);
            if (result != ScopeError::none)
                return result;
            // Conventional bridge aliases carry the same reservation obligation.
            needed |= target == index || (entry[0] == 2 && ancestor(inv, index, target)) ||
                      (reserved_route.registers == route.registers &&
                       reserved_route.requester == route.requester);
        }
        if (needed) {
            if (!ranges)
                return ScopeError::reserved;
            if (used == capacity)
                return ScopeError::unsupported;
            // Preserve deterministic address order across DMAR table layouts.
            size_t position = used++;
            while (position && ranges[position - 1].begin > begin) {
                ranges[position] = ranges[position - 1];
                --position;
            }
            ranges[position] = {begin, inclusive_end + 1};
        }
    }
    // Failed calls leave count/output unpublished; scratch entries are not evidence.
    output = route;
    count = used;
    return ScopeError::none;
}
}

namespace kernel::iommu {
ScopeError resolve_unreserved(const acpi::IoFirmware& fw, const pci::Inventory& inv,
                              pci::Config config, size_t index, Scope& output) {
    if (!fw.dmar.length)
        return resolve(fw, inv, config, index, output);
    size_t count;
    return inspect_intel_route(fw, inv, config, index, output, nullptr, 0, count);
}

ScopeError check_amd_endpoint(const acpi::IoTable& table, const Scope& unit, uint16_t requester) {
    if (!table.understood || unit.vendor != Vendor::amd)
        return ScopeError::unsupported;
    for (size_t i = 0; i < table.count; ++i) {
        const auto& record = table.records[i];
        if (record.type != 0x10 && record.type != 0x11)
            return ScopeError::unsupported;
        const auto* p = table.bytes + record.offset;
        if (get(p + 16, 2) != unit.segment)
            continue;
        for (size_t at = record.type == 0x10 ? 24 : 40; at < record.length;) {
            const auto* entry = p + at;
            const size_t bytes = size_t(4) << (entry[0] >> 6);
            if (bytes > record.length - at)
                return ScopeError::topology;
            if (entry[0] == 0x48 && get(entry + 5, 2) == requester)
                return ScopeError::ambiguous;
            at += bytes;
        }
    }
    return ScopeError::none;
}

bool identify_amd_unit(const acpi::IoTable& table, size_t index, pci::Config config, Scope& out) {
    if (!table.understood || index >= table.count || !config.read)
        return false;
    const auto& record = table.records[index];
    if ((record.type != 0x10 && record.type != 0x11) ||
        record.length < (record.type == 0x10 ? 24 : 40) || record.offset > table.length ||
        record.length > table.length - record.offset)
        return false;
    const auto* p = table.bytes + record.offset;
    const uint16_t id = get(p + 4, 2), cap = get(p + 6, 2), segment = get(p + 16, 2);
    const uint64_t base = get(p + 8, 8);
    if (!base || (base & 0x3fff) || cap < 0x40 || cap > 0xf4 || (cap & 3))
        return false;
    const pci::Address unit{segment, uint8_t(id >> 8), uint8_t((id >> 3) & 31), uint8_t(id & 7)};
    auto read = [&](unsigned offset, uint32_t& value) {
        return config.read(config.context, unit, offset, 4, value);
    };
    uint32_t cls, header, low, high;
    if (!read(8, cls) || (cls >> 8) != 0x080600 || !read(cap, header) || (header & 255) != 0x0f ||
        !read(cap + 4, low) || low != (uint32_t(base) | 1) || !read(cap + 8, high) ||
        high != uint32_t(base >> 32))
        return false;
    out = {Vendor::amd, base, segment, 0, id, 4, p[1]};
    return true;
}

ScopeError inspect_amd_special(const acpi::IoFirmware& firmware, const Scope& unit,
                               AmdSpecial device, uint8_t id, uint16_t& requester,
                               uint8_t& settings) {
    if (unit.vendor != Vendor::amd)
        return ScopeError::unsupported;
    const auto& ivrs = firmware.ivrs;
    if (!ivrs.understood || ivrs.length < 48) {
        return ScopeError::unsupported;
    }
    bool found = false, owned = false;
    uint8_t seen = 0, flags = 0;
    uint16_t source = 0, owner_id = 0, segment = 0;
    uint64_t registers = 0;
    for (size_t r = 0; r < ivrs.count; ++r) {
        const auto& record = ivrs.records[r];
        if (record.type != 0x10 && record.type != 0x11) {
            return ScopeError::unsupported;
        }
        const auto* p = ivrs.bytes + record.offset;
        for (size_t s = record.type == 0x10 ? 24 : 40; s < record.length;) {
            const auto* e = p + s;
            const auto length = size_t(4) << (e[0] >> 6);
            if (length > record.length - s) {
                return ScopeError::topology;
            }
            s += length;
            if (e[0] != 0x48 || e[7] != static_cast<uint8_t>(device) || e[4] != id) {
                continue;
            }
            const uint8_t kind = record.type == 0x10 ? 1 : 2;
            if (found && ((seen & kind) || flags != e[3] || source != get(e + 5, 2) ||
                          registers != get(p + 8, 8) || owner_id != get(p + 4, 2) ||
                          segment != get(p + 16, 2))) {
                return ScopeError::ambiguous;
            }
            found = true;
            seen |= kind;
            flags = e[3];
            source = get(e + 5, 2);
            registers = get(p + 8, 8);
            owner_id = get(p + 4, 2);
            segment = get(p + 16, 2);
            owned =
                registers == unit.registers && owner_id == unit.unit_id && segment == unit.segment;
        }
    }
    if (!found || !owned) {
        return ScopeError::absent;
    }
    settings = flags;
    requester = source;
    return ScopeError::none;
}

ScopeError inspect_ioapic(const acpi::IoFirmware& firmware, const Scope& unit, uint8_t id,
                          uint16_t& requester, uint8_t& settings, const pci::Inventory* inventory) {
    if (unit.vendor == Vendor::amd)
        return inspect_amd_special(firmware, unit, AmdSpecial::ioapic, id, requester, settings);
    const auto& table = firmware.dmar;
    if (unit.vendor != Vendor::intel || !table.understood || table.length < 48 ||
        !(table.bytes[37] & 1)) {
        return ScopeError::unsupported;
    }
    bool found = false, owned = false;
    uint16_t source = 0;
    for (size_t r = 0; r < table.count; ++r) {
        const auto& record = table.records[r];
        const auto* p = table.bytes + record.offset;
        if (record.type != 0) {
            continue;
        }
        for (size_t s = 16; s < record.length; s += p[s + 1]) {
            const auto* e = p + s;
            if (e[0] != 3 || e[4] != id) {
                continue;
            }
            if (found) {
                return ScopeError::ambiguous;
            }
            // The leaf can be a pseudo-BDF with no PCI function. Resolve the
            // bridge prefix through enumeration and take the final devfn from DMAR.
            const unsigned leaf = e[1] - 2;
            uint8_t bus = e[5];
            if (leaf != 6) {
                size_t bridge;
                if (!inventory || !path(*inventory, get(p + 6, 2), e, bridge, true))
                    return ScopeError::topology;
                bus = inventory->functions[bridge].secondary;
            }
            owned = get(p + 6, 2) == unit.segment && get(p + 8, 8) == unit.registers;
            source = (uint16_t(bus) << 8) | (e[leaf] << 3) | e[leaf + 1];
            found = true;
        }
    }
    if (!found || !owned) {
        return ScopeError::absent;
    }
    settings = 0;
    requester = source;
    return ScopeError::none;
}

ScopeError resolve_ioapic(const acpi::IoFirmware& firmware, const Scope& unit, uint8_t id,
                          uint16_t& requester) {
    uint16_t source;
    uint8_t settings;
    const auto error = inspect_ioapic(firmware, unit, id, source, settings);
    if (error != ScopeError::none)
        return error;
    if (settings)
        return ScopeError::unsupported;
    requester = source;
    return ScopeError::none;
}

}

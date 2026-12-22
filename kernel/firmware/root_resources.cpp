// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi_resources.hpp>

namespace kernel::acpi {
namespace {
bool window(NamespaceRoot& root, uint8_t type, uint64_t begin, uint64_t size, bool producer,
            uint8_t writable = 0, uint8_t caching = 0, uint8_t range_type = 0) {
    if (!size) {
        return true; // Disabled/empty descriptor carries no extent.
    }
    device::Range range;
    if (type > UACPI_RANGE_BUS || !device::Range::from_size(begin, size, range) ||
        (type == UACPI_RANGE_IO && range.end > 65536) ||
        (type == UACPI_RANGE_BUS && range.end > 256) ||
        !root.windows.ensure(root.window_count + 1)) {
        return false;
    }
    root.windows[root.window_count++] = {
        range, static_cast<ResourceSpace>(type), writable, caching, range_type, producer};
    return true;
}

template <typename T> bool address(NamespaceRoot& root, const T& descriptor) {
    const auto& common = descriptor.common;
    if (!descriptor.address_length) {
        return true;
    }
    // Preserve only unambiguous, fixed, untranslated windows. Dynamic allocation,
    // subtractive forwarding and translated roots need additional policy.
    if (common.type > UACPI_RANGE_BUS || common.direction > UACPI_CONSUMER ||
        common.decode_type != UACPI_POSITIVE_DECODE ||
        common.fixed_min_address != UACPI_ADDRESS_FIXED ||
        common.fixed_max_address != UACPI_ADDRESS_FIXED || descriptor.translation_offset ||
        descriptor.maximum < descriptor.minimum ||
        uint64_t(descriptor.maximum) - descriptor.minimum !=
            uint64_t(descriptor.address_length) - 1) {
        return false;
    }
    const auto& attribute = common.attribute;
    if ((common.type == UACPI_RANGE_MEMORY &&
         (attribute.memory.translation || attribute.memory.write_status > 1 ||
          attribute.memory.caching > 3 || attribute.memory.range_type > 3)) ||
        (common.type == UACPI_RANGE_IO &&
         (attribute.io.translation || attribute.io.translation_type))) {
        return false;
    }
    return window(root, common.type, descriptor.minimum, descriptor.address_length,
                  common.direction == UACPI_PRODUCER,
                  common.type == UACPI_RANGE_MEMORY ? attribute.memory.write_status : 0,
                  common.type == UACPI_RANGE_MEMORY ? attribute.memory.caching : 0,
                  common.type == UACPI_RANGE_MEMORY ? attribute.memory.range_type
                                                    : attribute.io.range_type);
}

}

bool append_root_resource(NamespaceRoot& root, const uacpi_resource& descriptor) {
    bool ok = false;
    switch (descriptor.type) {
    case UACPI_RESOURCE_TYPE_ADDRESS16:
        ok = !descriptor.address16.source.length && address(root, descriptor.address16);
        break;
    case UACPI_RESOURCE_TYPE_ADDRESS32:
        ok = !descriptor.address32.source.length && address(root, descriptor.address32);
        break;
    case UACPI_RESOURCE_TYPE_ADDRESS64:
        ok = !descriptor.address64.source.length && address(root, descriptor.address64);
        break;
    case UACPI_RESOURCE_TYPE_ADDRESS64_EXTENDED:
        ok = descriptor.address64_extended.revision_id == 1 &&
             !descriptor.address64_extended.attributes &&
             address(root, descriptor.address64_extended);
        break;
    case UACPI_RESOURCE_TYPE_IO: {
        const auto& io = descriptor.io;
        ok = io.minimum == io.maximum && io.decode_type == UACPI_DECODE_16 &&
             window(root, UACPI_RANGE_IO, io.minimum, io.length, false, 0);
        break;
    }
    case UACPI_RESOURCE_TYPE_FIXED_IO:
        ok = window(root, UACPI_RANGE_IO, descriptor.fixed_io.address, descriptor.fixed_io.length,
                    false, 0);
        break;
    case UACPI_RESOURCE_TYPE_MEMORY24: {
        // The native uACPI descriptor preserves the AML encoding: memory24
        // addresses and length are in 256-byte units, unlike memory32.
        const auto& memory = descriptor.memory24;
        const auto begin = uint64_t(memory.minimum) << 8;
        const auto bytes = uint64_t(memory.length) << 8;
        ok = memory.write_status <= 1 && memory.minimum == memory.maximum &&
             begin + bytes <= (1ull << 24) &&
             window(root, UACPI_RANGE_MEMORY, begin, bytes, false, memory.write_status);
        break;
    }
    case UACPI_RESOURCE_TYPE_MEMORY32: {
        const auto& memory = descriptor.memory32;
        ok = memory.write_status <= 1 && memory.minimum == memory.maximum &&
             uint64_t(memory.minimum) + memory.length <= (1ull << 32) &&
             window(root, UACPI_RANGE_MEMORY, memory.minimum, memory.length, false,
                    memory.write_status);
        break;
    }
    case UACPI_RESOURCE_TYPE_FIXED_MEMORY32:
        ok =
            descriptor.fixed_memory32.write_status <= 1 &&
            uint64_t(descriptor.fixed_memory32.address) + descriptor.fixed_memory32.length <=
                (1ull << 32) &&
            window(root, UACPI_RANGE_MEMORY, descriptor.fixed_memory32.address,
                   descriptor.fixed_memory32.length, false, descriptor.fixed_memory32.write_status);
        break;
    case UACPI_RESOURCE_TYPE_END_TAG:
        ok = true;
        break;
    default:
        break;
    }
    return ok;
}

bool finish_root(NamespaceRoot& root, uint64_t segment, uint64_t base_bus,
                 const NamespaceRoots& previous) {
    if (segment > UINT16_MAX || base_bus > UINT8_MAX || root.window_count > root.windows.size ||
        previous.count > previous.roots.size) {
        return false;
    }
    unsigned buses = 0;
    uint8_t last_bus = 0;
    for (size_t i = 0; i < root.window_count; ++i) {
        const auto& candidate = root.windows[i];
        if (candidate.space == ResourceSpace::bus) {
            if (!candidate.producer || candidate.range.begin != base_bus ||
                candidate.range.end <= base_bus || candidate.range.end > 256) {
                return false;
            }
            ++buses;
            last_bus = candidate.range.end - 1;
        }
        for (size_t j = 0; j < i; ++j) {
            if (root.windows[j].space == candidate.space &&
                root.windows[j].range.overlaps(candidate.range)) {
                return false;
            }
        }
    }
    if (buses != 1) {
        return false;
    }
    for (size_t i = 0; i < previous.count; ++i) {
        const auto& other = previous.roots[i];
        if (other.segment == segment && other.first_bus <= last_bus && base_bus <= other.last_bus) {
            return false;
        }
    }
    root.segment = segment;
    root.first_bus = base_bus;
    root.last_bus = last_bus;
    return true;
}

}

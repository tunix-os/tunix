// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi_resources.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace kernel::acpi;

namespace {
NamespaceRoots previous;

uacpi_resource descriptor(unsigned type, uint64_t begin, uint64_t size) {
    uacpi_resource resource{};
    resource.type = UACPI_RESOURCE_TYPE_ADDRESS64;
    auto& d = resource.address64;
    d.common.type = type;
    d.common.direction = UACPI_PRODUCER;
    d.common.fixed_min_address = d.common.fixed_max_address = UACPI_ADDRESS_FIXED;
    d.minimum = begin;
    d.maximum = begin + size - 1;
    d.address_length = size;
    return resource;
}

void rejected(const uacpi_resource& resource) {
    NamespaceRoot root{};
    assert(root.windows.ensure(1));
    root.window_count = 1;
    root.windows[0].range = {123, 456};
    assert(!append_root_resource(root, resource));
    assert(root.window_count == 1 && root.windows[0].range.begin == 123 &&
           root.windows[0].range.end == 456);
}
}

int main() {
    NamespaceRoot root{};
    auto bus = descriptor(UACPI_RANGE_BUS, 32, 32);
    assert(append_root_resource(root, bus));
    auto high = descriptor(UACPI_RANGE_MEMORY, 0x100000000ull, 0x800000000ull);
    high.address64.common.attribute.memory = {1, UACPI_PREFETCHABLE, UACPI_RANGE_TYPE_MEMORY, 0};
    assert(append_root_resource(root, high));
    assert(root.windows[1].range.end == 0x900000000ull);
    assert(root.windows[1].writable && root.windows[1].caching == UACPI_PREFETCHABLE);
    assert(finish_root(root, 7, 32, previous));
    assert(root.first_bus == 32 && root.last_bus == 63 && root.segment == 7);
    assert(previous.roots.ensure(1));
    previous.count = 1;
    previous.roots[0].segment = root.segment;
    previous.roots[0].first_bus = root.first_bus;
    previous.roots[0].last_bus = root.last_bus;
    assert(!finish_root(root, 7, 32, previous));
    assert(finish_root(root, 8, 32, previous));
    assert(!finish_root(root, 8, 0, previous));
    assert(!finish_root(root, 65536, 32, previous));
    assert(!finish_root(root, 8, 256, previous));
    auto invalid = high;
    invalid.address64.translation_offset = 4096;
    rejected(invalid);
    invalid = high;
    invalid.address64.common.decode_type = UACPI_SUBTRACTIVE_DECODE;
    rejected(invalid);
    invalid = high;
    invalid.address64.common.fixed_min_address = UACPI_ADDRESS_NOT_FIXED;
    rejected(invalid);
    invalid = high;
    invalid.address64.maximum--;
    rejected(invalid);
    invalid = high;
    invalid.address64.common.attribute.memory.translation = 1;
    rejected(invalid);
    invalid = high;
    invalid.address64.source.length = 1;
    rejected(invalid);
    rejected(descriptor(UACPI_RANGE_MEMORY, UINT64_MAX - 15, 16));
    rejected(descriptor(UACPI_RANGE_IO, 65535, 2));
    rejected(descriptor(UACPI_RANGE_BUS, 255, 2));
    rejected(descriptor(3, 0, 1));
    invalid = {};
    invalid.type = UACPI_RESOURCE_TYPE_GENERIC_REGISTER;
    rejected(invalid);
    invalid.type = UACPI_RESOURCE_TYPE_FIXED_MEMORY32;
    invalid.fixed_memory32 = {1, UINT32_MAX, 2};
    rejected(invalid);
    invalid = {};
    invalid.type = UACPI_RESOURCE_TYPE_IO;
    invalid.io = {UACPI_DECODE_10, 0x300, 0x300, 1, 8};
    rejected(invalid);
    invalid.io.decode_type = UACPI_DECODE_16;
    assert(append_root_resource(root, invalid));
    assert(!root.windows[2].producer && root.windows[2].range.end == 0x308);
    uacpi_resource legacy{};
    legacy.type = UACPI_RESOURCE_TYPE_MEMORY24;
    legacy.memory24 = {1, 0xa000, 0xa000, 0x100, 0x100};
    assert(append_root_resource(root, legacy));
    assert(root.windows[root.window_count - 1].range.begin == 0xa00000 &&
           root.windows[root.window_count - 1].range.end == 0xa10000);
    legacy.memory24.maximum++;
    rejected(legacy);
    legacy.memory24 = {1, 0xffff, 0xffff, 0, 2};
    rejected(legacy);
    legacy.type = UACPI_RESOURCE_TYPE_MEMORY32;
    legacy.memory32 = {0, 0xff000000, 0xff000000, 4096, 8192};
    assert(append_root_resource(root, legacy));
    assert(root.windows[root.window_count - 1].range.end == 0xff002000 &&
           !root.windows[root.window_count - 1].producer);
    legacy.memory32 = {1, UINT32_MAX, UINT32_MAX, 0, 2};
    rejected(legacy);
    auto empty = descriptor(UACPI_RANGE_MEMORY, 0, 0);
    const auto count = root.window_count;
    assert(append_root_resource(root, empty) && root.window_count == count);
    assert(append_root_resource(root, high));
    assert(!finish_root(root, 8, 32, previous)); // overlapping root windows
    root = {};
    assert(!finish_root(root, 0, 0, previous)); // no bus descriptor
    assert(append_root_resource(root, bus));
    bus.address64.common.direction = UACPI_CONSUMER;
    root = {};
    assert(append_root_resource(root, bus));
    assert(!finish_root(root, 8, 32, previous));
    root = {};
    for (size_t i = 0; i < 128; ++i) {
        assert(append_root_resource(root, high));
    }
    assert(root.window_count == 128);
    // Narrow descriptors must widen before arithmetic; 0..65535 is 65536 ports.
    uacpi_resource narrow{};
    narrow.type = UACPI_RESOURCE_TYPE_ADDRESS32;
    narrow.address32.common = high.address64.common;
    narrow.address32.common.type = UACPI_RANGE_IO;
    narrow.address32.common.attribute = {};
    narrow.address32.maximum = 65535;
    narrow.address32.address_length = 65536;
    root = {};
    assert(append_root_resource(root, narrow));
    assert(root.windows[0].range.end == 65536);
    std::puts("PASS: ACPI root resources, bounds, attributes, conflicts and rollback");
}

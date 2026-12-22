// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/virtual_memory.hpp>
#include <kernel/heap.hpp>
#include <kernel/frame_cache.hpp>

extern "C" char kernel_text_start[];

namespace kernel::memory {
bool paging_failure_self_test();

// Check permissions, alias rules, ownership markers, and rollback before
// concurrent thread tests add scheduling and remote reclamation to the picture.
bool virtual_memory_self_test() {
    if (!paging_failure_self_test())
        return false;
    drain_frame_caches();
    const auto before = pages.free_pages();
    const auto frame = pages.allocate();
    if (!frame)
        return false;
    const VirtualAddress va{mapping_base};
    Mapping mapping;
    if (map_page({1}, {frame}, Access::read_write) ||
        map_page({0x0000800000000000ull}, {frame}, Access::read_write) ||
        map_page(va, {frame + 1}, Access::read_write) ||
        map_page(va, {frame}, Access::read_write, Cache::uncached) ||
        map_page(va, {reinterpret_cast<uintptr_t>(kernel_text_start) - kernel_base},
                 Access::read_write))
        return false;
    if (!map_page(va, {frame}, Access::read_write) || map_page(va, {frame}, Access::read_only))
        return false;
    auto* alias = reinterpret_cast<volatile uint64_t*>(va.value);
    auto* direct = static_cast<volatile uint64_t*>(physical_pointer({frame}));
    *alias = 0x1234abcd;
    if (!direct || *direct != *alias || !protect_page(va, Access::read_only) ||
        !query(va, mapping) || mapping.access != Access::read_only || mapping.executable ||
        mapping.physical.value != frame || !protect_page(va, Access::read_write))
        return false;
    *alias = 0xfedcba98;
    if (*direct != *alias || !unmap_page(va) || query(va, mapping) || unmap_page(va))
        return false;
    const auto replacement = pages.allocate();
    if (!replacement)
        return false;
    *static_cast<volatile uint64_t*>(physical_pointer({replacement})) = 0x55aa55aa;
    if (!map_page(va, {replacement}, Access::read_write) || *alias != 0x55aa55aa ||
        !unmap_page(va) || !pages.release(replacement))
        return false;
    // An MMIO mapping is installed and inspected, but no device is touched.
    if (!physical_pointer({0xfee00000})) {
        if (!map_page({va.value + page_size}, {frame}, Access::read_write) ||
            map_mmio(va, {0xfee00000}, 2) || query(va, mapping) ||
            !query({va.value + page_size}, mapping) || mapping.physical.value != frame ||
            !unmap_page({va.value + page_size}))
            return false;
        if (!map_mmio(va, {0xfee00000}, 2) || !query(va, mapping) ||
            mapping.cache != Cache::uncached || mapping.executable || !unmap_page(va) ||
            !unmap_page({va.value + page_size}))
            return false;
        const auto device = map_device({0xfee00000}, 2);
        const auto second_device = map_device({0xfec00000}, 1);
        const auto address = reinterpret_cast<uintptr_t>(device.base);
        if (!device.base || !second_device.base || device.base == second_device.base ||
            !query({address}, mapping) || mapping.physical.value != 0xfee00000 ||
            mapping.cache != Cache::uncached || mapping.executable || unmap_page({address}) ||
            protect_page({address}, Access::read_only) ||
            map_page({mapping_end - page_size}, {frame}, Access::read_only) ||
            unmap_device({device.base, 1}) || unmap_device({device.base, 3}) ||
            !unmap_device(device) || unmap_device(device) || !unmap_device(second_device) ||
            query({address}, mapping))
            return false;
    }
    uint8_t byte;
    if (map_device({frame}, 1).base || map_device({0xfee00001}, 1).base ||
        map_device({0xfee00000}, SIZE_MAX).base ||
        copy_firmware(boot_information(), {frame}, &byte, 1) ||
        copy_firmware(boot_information(), {0xb8000}, &byte, 1) ||
        copy_firmware(boot_information(), {UINT64_MAX}, &byte, 1))
        return false;
    if (!pages.release(frame))
        return false;
    const auto allocation = allocate_pages(3, true);
    if (!allocation.base)
        return false;
    const auto base = reinterpret_cast<uintptr_t>(allocation.base);
    if (query({base - page_size}, mapping) || free_pages({allocation.base, 2, true}) ||
        free_pages({allocation.base, 3, false}) || unmap_page({base}))
        return false;
    auto* bytes = static_cast<volatile uint8_t*>(allocation.base);
    for (size_t i = 0; i < 3 * page_size; ++i) {
        if (bytes[i])
            return false;
        bytes[i] = i;
    }
    if (!free_pages(allocation) || free_pages(allocation) || query({base}, mapping))
        return false;
    drain_frame_caches();
    return pages.free_pages() == before;
}

// Test exact-pointer ownership and object reuse against the real VM-backed
// heap, complementing the hosted tests with synthetic backing storage.
bool heap_self_test() {
    trim_heap();
    drain_frame_caches();
    const auto before = pages.free_pages();
    void* objects[64];
    for (size_t i = 0; i < 64; ++i) {
        const auto size = size_t(1) << (i % 12);
        const auto alignment = size_t(1) << (i % 9);
        objects[i] = allocate(size, alignment);
        if (!objects[i] || reinterpret_cast<uintptr_t>(objects[i]) % alignment)
            return false;
        auto* bytes = static_cast<volatile uint8_t*>(objects[i]);
        for (size_t j = 0; j < size; ++j)
            bytes[j] = i;
    }
    if (allocate(0) || allocate(SIZE_MAX) || allocate(1, 3) || allocate_zeroed(SIZE_MAX, 2) ||
        deallocate(reinterpret_cast<void*>(1)) || deallocate(static_cast<uint8_t*>(objects[0]) + 1))
        return false;
    for (size_t i = 0; i < 64; ++i) {
        auto* bytes = static_cast<volatile uint8_t*>(objects[i]);
        for (size_t j = 0; j < (size_t(1) << (i % 12)); ++j)
            if (bytes[j] != i)
                return false;
        if (!deallocate(objects[i]) || deallocate(objects[i]))
            return false;
    }
    auto* large = static_cast<volatile uint8_t*>(allocate_zeroed(3, 7000, 4096));
    if (!large || reinterpret_cast<uintptr_t>(large) % 4096)
        return false;
    for (size_t i = 0; i < 21000; ++i)
        if (large[i])
            return false;
    if (!deallocate(const_cast<uint8_t*>(large)))
        return false;
    trim_heap();
    drain_frame_caches();
    return pages.free_pages() == before;
}
}

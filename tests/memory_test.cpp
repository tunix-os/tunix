// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/memory.hpp>
#include <kernel/folio.hpp>
#include <assert.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include <thread>
#include <atomic>

using namespace kernel::memory;

namespace {
struct Region {
    uint64_t base, length;
    uint32_t type;
};

struct Fixture {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(8);

    void put32(size_t offset, uint32_t value) {
        for (unsigned i = 0; i < 4; ++i)
            bytes[offset + i] = value >> (i * 8);
    }

    void put64(size_t offset, uint64_t value) {
        put32(offset, value);
        put32(offset + 4, value >> 32);
    }

    void map(std::initializer_list<Region> regions, size_t stride = 24) {
        const auto offset = bytes.size();
        bytes.resize(offset + 16 + regions.size() * stride);
        put32(offset, 6);
        put32(offset + 4, 16 + regions.size() * stride);
        put32(offset + 8, stride);
        size_t entry = offset + 16;
        for (const auto& region : regions) {
            put64(entry, region.base);
            put64(entry + 8, region.length);
            put32(entry + 16, region.type);
            entry += stride;
        }
        bytes.resize((bytes.size() + 7) & ~size_t(7));
    }

    void module(uint32_t begin, uint32_t end) {
        const auto offset = bytes.size();
        bytes.resize(offset + 24);
        put32(offset, 3);
        put32(offset + 4, 17);
        put32(offset + 8, begin);
        put32(offset + 12, end);
    }

    void acpi(uint32_t type, size_t payload) {
        const auto offset = bytes.size();
        bytes.resize(offset + ((payload + 15) & ~size_t(7)));
        put32(offset, type);
        put32(offset + 4, payload + 8);
        bytes[offset + 8] = type;
    }

    void finish() {
        const auto offset = bytes.size();
        bytes.resize(offset + 8);
        put32(offset + 4, 8);
        put32(0, bytes.size());
    }

    bool parse(BootInfo& info) {
        return info.parse(bytes.data(), bytes.size());
    }
};

void relocation_tests() {
    constexpr uint64_t mib = 1ull << 20;
    constexpr Range image{mib, 3 * mib}, info{9 * mib, 9 * mib + page_size};
    BootInfo boot;
    Fixture map;
    map.map({{mib, 14 * mib, 1}, {5 * mib, page_size, 2}});
    map.module(7 * mib, 8 * mib);
    map.finish();
    assert(map.parse(boot));
    // The relocation list occupies the first slot after the image. Subsequent
    // candidates overlap reserved memory, a module or the Multiboot structure.
    for (unsigned i = 0; i != 8; ++i)
        assert(boot.relocate(image, info, image.end + 4, i) == (10 + 2 * (i % 2)) * mib);
    assert(!boot.relocate(image, info, 14 * mib, 0));

    map.bytes.resize(map.bytes.size() - 8);
    const auto tag = map.bytes.size();
    map.bytes.resize(tag + 56);
    map.put32(tag, 17);
    map.put32(tag + 4, 56);
    map.put32(tag + 8, 40);
    map.put32(tag + 12, 1);
    map.put32(tag + 16, 7);
    map.put64(tag + 24, 13 * mib);
    map.put64(tag + 40, 2 * mib / page_size);
    map.put64(tag + 48, 8);
    map.finish();
    assert(map.parse(boot) && boot.relocate(image, info, image.end + 4, 0) == 12 * mib);
    map.put64(tag + 48, (1ull << 63) | 8);
    assert(map.parse(boot) && !boot.relocate(image, info, image.end + 4, 0));
}

// Malformed tag sizes and overflowing ranges must fail before a borrowed
// BootInfo view becomes visible to allocator or firmware consumers.
void efi_tests() {
    Fixture f;
    f.map({{0, 0x1000000, 1}, {0x1000, 0x1000, 2}});
    f.module(0x2000, 0x3000);
    const auto efi = f.bytes.size();
    f.bytes.resize(efi + 16);
    f.put32(efi, 12);
    f.put32(efi + 4, 16);
    const auto frame = f.bytes.size();
    f.bytes.resize(frame + 40);
    f.put32(frame, 8);
    f.put32(frame + 4, 38);
    f.put64(frame + 8, 0x800000);
    f.put32(frame + 16, 3200);
    f.put32(frame + 20, 800);
    f.put32(frame + 24, 600);
    f.bytes[frame + 28] = 32;
    f.bytes[frame + 29] = 1;
    f.bytes[frame + 32] = 16;
    f.bytes[frame + 33] = 8;
    f.bytes[frame + 34] = 8;
    f.bytes[frame + 35] = 8;
    f.bytes[frame + 36] = 0;
    f.bytes[frame + 37] = 8;
    f.finish();
    BootInfo info;
    assert(f.parse(info) && info.efi());
    assert(info.framebuffer().bytes == 3200 * 600);
    assert(!info.usable({0x800000, 0x801000}));
    assert(info.ap_page({0x100000, 0x200000}, {0x3000, 0x4000}) == 0x4000);
    PageAllocator allocator;
    assert(allocator.initialize(info, {0x100000, 0x200000}, {0x3000, 0x4000}));
    assert(!allocator.allocate(1, 1, 0x800000, 0x801000));
    for (unsigned mode = 0; mode < 7; ++mode) {
        auto bad = f;
        if (mode == 0)
            bad.put32(efi, 18); // Live EFI boot services.
        if (mode == 1)
            bad.put32(frame + 4, 32); // Missing RGB fields.
        if (mode == 2)
            bad.put64(frame + 8, UINT64_MAX - 100);
        if (mode == 3)
            bad.put32(frame + 16, 8); // Pitch smaller than a row.
        if (mode == 4)
            bad.bytes[frame + 34] = 16; // Overlapping channels.
        if (mode == 5)
            bad.bytes[frame + 33] = 9; // Unsupported channel width.
        if (mode == 6) {
            bad.put32(frame + 16, UINT32_MAX);
            bad.put32(frame + 24, UINT32_MAX); // Exceeds the framebuffer virtual range.
        }
        assert(!bad.parse(info));
        assert(!info.efi() && !info.framebuffer().bytes && !info.region_count());
    }
    auto high_resolution = f;
    high_resolution.put32(frame + 16, 8192 * 4);
    high_resolution.put32(frame + 20, 8192);
    high_resolution.put32(frame + 24, 4320);
    assert(high_resolution.parse(info) && info.framebuffer().bytes == 8192ull * 4 * 4320);
    auto high = f;
    high.put64(frame + 8, 0x120000000ull);
    assert(high.parse(info) && info.framebuffer().address == 0x120000000ull);
    high.put64(frame + 8, 0x4000000000ull); // N100 firmware GOP aperture: 256 GiB.
    assert(high.parse(info) && info.framebuffer().address == 0x4000000000ull);
    assert(info.overlaps_framebuffer({0x4000000000ull, 0x4000001000ull}));
    auto rgb24 = f;
    rgb24.bytes[frame + 28] = 24;
    rgb24.put32(frame + 16, 2404); // Padded 24-bit rows.
    assert(rgb24.parse(info));
    auto unaligned = f;
    unaligned.put64(frame + 8, 0x800080);
    assert(unaligned.parse(info));
    assert(info.overlaps_framebuffer({0x800000, 0x800010}));
    auto unavailable = f;
    // Reserve every candidate trampoline page: failure must not select firmware storage.
    unavailable.put32(8 + 16 + 16, 2);
    assert(unavailable.parse(info) && !info.ap_page({}, {}));
}

void firmware_memory_tests() {
    Fixture bios;
    bios.map({{0x100000, 0x100000, 1},
              {0x200000, 0x200000, 4},
              {0x400000, 0x100000, 3},
              {0x500000, 0x100000, 2}});
    bios.module(0x210000, 0x211000);
    bios.finish();
    BootInfo info;
    FirmwareMemory policy;
    assert(bios.parse(info));
    assert(!info.firmware_memory({0x100000, 0x101000}, policy));
    assert(!info.firmware_memory({0x210000, 0x211000}, policy));
    assert(!info.firmware_memory({0x200001, 0x201000}, policy));
    assert(!info.firmware_memory({0x1ff000, 0x201000}, policy));
    assert(info.firmware_memory({0x200000, 0x201000}, policy) && policy.write_back && policy.nvs &&
           policy.writable);
    assert(info.firmware_memory({0x400000, 0x401000}, policy) && policy.write_back && !policy.nvs);
    assert(info.firmware_memory({0x500000, 0x501000}, policy) && !policy.write_back);
    assert(info.firmware_memory({0xf0000000, 0xf0001000}, policy) && !policy.write_back);

    auto efi = bios;
    efi.bytes.resize(efi.bytes.size() - 8);
    const auto tag = efi.bytes.size();
    efi.bytes.resize(tag + 16 + 48);
    efi.put32(tag, 17);
    efi.put32(tag + 4, 64);
    efi.put32(tag + 8, 48); // Extended descriptor stride, not sizeof(prefix).
    efi.put32(tag + 12, 1);
    efi.put32(tag + 16, 10); // EfiACPIMemoryNVS.
    efi.put64(tag + 24, 0x200000);
    efi.put64(tag + 40, 0x200); // NumberOfPages.
    efi.put64(tag + 48, 0xf);   // Supported UC/WC/WT/WB; choose WB.
    efi.finish();
    assert(efi.parse(info) && info.efi());
    assert(info.firmware_memory({0x200000, 0x201000}, policy) && policy.nvs && policy.write_back);
    // No EFI cache attributes for this reserved range: conservative UC.
    assert(info.firmware_memory({0x400000, 0x401000}, policy) && !policy.write_back);
    for (unsigned mode = 0; mode < 5; ++mode) {
        auto bad = efi;
        if (mode == 0) {
            bad.put32(tag + 8, 32);
        } else if (mode == 1) {
            bad.put32(tag + 12, 2);
        } else if (mode == 2) {
            bad.put64(tag + 24, 0x200001);
        } else if (mode == 3) {
            bad.put64(tag + 40, UINT64_MAX / page_size);
        } else {
            bad.put32(tag + 4, 63);
        }
        assert(!bad.parse(info));
        assert(!info.firmware_memory({0x200000, 0x201000}, policy));
    }
    // B650I AORUS ULTRA F34 runtime MMIO includes both I/O APIC pages.
    auto mmio = efi;
    mmio.put32(tag + 16, 11);
    mmio.put64(tag + 24, 0xf7000000);
    mmio.put64(tag + 40, 0x7e00);
    mmio.put64(tag + 48, 0x800000000000100dull);
    assert(mmio.parse(info));
    for (uint64_t base : {0xfec00000ull, 0xfec01000ull}) {
        assert(info.firmware_memory({base, base + page_size}, policy));
        assert(!policy.write_back && !policy.writable && !policy.nvs);
    }
    auto restricted = efi;
    restricted.put64(tag + 48, 8 | 0x20000); // Read-only EFI memory.
    assert(restricted.parse(info));
    assert(info.firmware_memory({0x200000, 0x201000}, policy) && !policy.writable);
    restricted.put64(tag + 48, 8 | 0x1000); // EFI write-protect also permits reads only.
    assert(restricted.parse(info));
    assert(info.firmware_memory({0x200000, 0x201000}, policy) && !policy.writable &&
           policy.write_back);
    restricted.put64(tag + 48, 8 | 0x2000); // Read-protect must still reject the view.
    assert(restricted.parse(info));
    assert(!info.firmware_memory({0x200000, 0x201000}, policy));
    restricted.put64(tag + 48, 4); // WT-only cannot silently become WB/UC.
    assert(restricted.parse(info));
    assert(!info.firmware_memory({0x200000, 0x201000}, policy));
    restricted.put64(tag + 48, 8);
    restricted.put32(tag + 16, 7); // EFI usable contradicts E820 reserved.
    assert(restricted.parse(info));
    assert(!info.firmware_memory({0x200000, 0x201000}, policy));

    auto duplicate = efi;
    duplicate.bytes.resize(duplicate.bytes.size() - 8);
    duplicate.bytes.resize(tag + 16 + 96);
    for (size_t i = 0; i < 48; ++i) {
        duplicate.bytes[tag + 64 + i] = duplicate.bytes[tag + 16 + i];
    }
    duplicate.put32(tag + 4, 112);
    duplicate.put64(tag + 96, 1); // Same range, conflicting cache policy.
    duplicate.finish();
    assert(duplicate.parse(info));
    assert(!info.firmware_memory({0x200000, 0x201000}, policy));
}

// Reserved graphics backing needs positive evidence in both maps. These tests
// exercise the production predicate without claiming device ownership or DMA.
void reserved_dma_tests() {
    Fixture f;
    f.map({{0x7c000000, 0x4800000, 2}});
    const auto tag = f.bytes.size();
    f.bytes.resize(tag + 64);
    f.put32(tag, 17);
    f.put32(tag + 4, 64);
    f.put32(tag + 8, 48);
    f.put32(tag + 12, 1);
    f.put32(tag + 16, 0); // EfiReservedMemoryType.
    f.put64(tag + 24, 0x7c000000);
    f.put64(tag + 40, 0x4800);
    f.finish();
    BootInfo info;
    const Range backing{0x7c000000, 0x80800000};
    assert(f.parse(info) && info.reserved_dma_memory(backing));
    assert(!info.reserved_dma_memory({backing.begin - 4096, backing.end}));
    assert(!info.reserved_dma_memory({backing.begin, backing.end + 4096}));
    assert(!info.reserved_dma_memory({backing.begin + 1, backing.end}));
    assert(!info.reserved_dma_memory({backing.end, backing.begin}));
    assert(!info.reserved_dma_memory({0x1000, 0x2000}));

    for (unsigned type = 1; type <= 15; ++type) {
        auto bad = f;
        bad.put32(tag + 16, type);
        assert(bad.parse(info) && !info.reserved_dma_memory(backing));
    }
    for (uint64_t attribute : {0x1000ull, 0x2000ull, 0x20000ull, 0x8000000000000000ull}) {
        auto bad = f;
        bad.put64(tag + 48, attribute);
        assert(bad.parse(info) && !info.reserved_dma_memory(backing));
    }
    for (unsigned type : {1u, 3u, 4u, 5u}) {
        auto bad = f;
        bad.put32(40, type); // E820 entry type.
        assert(bad.parse(info) && !info.reserved_dma_memory(backing));
    }
    auto module = f;
    module.bytes.resize(module.bytes.size() - 8);
    module.module(backing.begin, backing.begin + 4096);
    module.finish();
    assert(module.parse(info) && !info.reserved_dma_memory(backing));

    auto conflict = f;
    conflict.bytes.resize(conflict.bytes.size() - 8);
    conflict.bytes.resize(tag + 112);
    for (size_t i = 0; i < 48; ++i)
        conflict.bytes[tag + 64 + i] = conflict.bytes[tag + 16 + i];
    conflict.put32(tag + 4, 112);
    conflict.put32(tag + 64, 7); // Contradictory EFI conventional RAM.
    conflict.finish();
    assert(conflict.parse(info) && !info.reserved_dma_memory(backing));

    auto missing = f;
    missing.put64(tag + 24, 0x90000000);
    assert(missing.parse(info) && !info.reserved_dma_memory(backing));
    Fixture bios;
    bios.map({{backing.begin, backing.end - backing.begin, 2}});
    bios.finish();
    assert(bios.parse(info) && !info.reserved_dma_memory(backing));
}

void parser_tests() {
    BootInfo info;
    for (const char* command : {"quiet root=tunix:disk1p2 log_buf_len=4M", "root=", "root=a root=b",
                                "log_buf_len=1M log_buf_len=4M"}) {
        Fixture image;
        image.map({{0x100000, 0x10000, 1}});
        const auto start = image.bytes.size();
        const auto bytes = 8 + strlen(command) + 1;
        image.bytes.resize(start + ((bytes + 7) & ~size_t(7)));
        image.put32(start, 1);
        image.put32(start + 4, bytes);
        memcpy(image.bytes.data() + start + 8, command, bytes - 8);
        image.finish();
        assert(image.parse(info));
        char source[128];
        if (command[0] == 'q') {
            assert(info.root_source(source, sizeof(source)) && !strcmp(source, "tunix:disk1p2"));
            assert(!info.root_source(source, 4));
            ByteView value;
            assert(info.argument("log_buf_len", value) && value.size == 2 &&
                   !memcmp(value.data, "4M", 2));
            assert(info.argument("log_buf", value) && !value.data && !value.size);
        } else if (command[0] == 'r') {
            assert(!info.root_source(source, sizeof(source)));
        } else {
            ByteView value;
            assert(!info.argument("log_buf_len", value));
            assert(info.root_source(source, sizeof(source)) && !source[0]);
        }
    }
    Fixture valid;
    valid.map({{0x100000, 0x10000, 1}}, 32); // Forward-compatible entry stride.
    valid.finish();
    assert(valid.parse(info));
    assert(info.region_count() == 1);
    uint32_t type;
    const auto range = info.region(0, type);
    assert(range.begin == 0x100000 && range.end == 0x110000 && type == 1);
    assert(!info.parse(nullptr, 16));
    assert(!info.parse(valid.bytes.data(), valid.bytes.size() - 1));
    for (size_t size = 0; size < valid.bytes.size(); ++size)
        assert(!info.parse(valid.bytes.data(), size));
    for (const auto offset : {size_t(0), size_t(4), size_t(12), size_t(16), size_t(20)}) {
        auto bad = valid;
        bad.put32(offset, 1);
        assert(!bad.parse(info));
        assert(info.region_count() == 0); // Failed parse never exposes stale data.
    }
    auto bad_end = valid;
    bad_end.put32(bad_end.bytes.size() - 4, 7);
    assert(!bad_end.parse(info));
    auto no_end = valid;
    no_end.put32(no_end.bytes.size() - 8, 99);
    assert(!no_end.parse(info));
    Fixture missing;
    missing.finish();
    assert(!missing.parse(info));
    Fixture duplicate;
    duplicate.map({{0x100000, 4096, 1}});
    duplicate.map({{0x200000, 4096, 1}});
    duplicate.finish();
    assert(!duplicate.parse(info));
    Fixture overflow;
    overflow.map({{UINT64_MAX - 100, 4096, 1}});
    overflow.finish();
    assert(!overflow.parse(info));
    Fixture module;
    module.map({{0x100000, 0x100000, 1}});
    module.module(0x102000, 0x101000);
    module.finish();
    assert(!module.parse(info));
    module.put32(60, 0x103000);
    assert(module.parse(info));
    Range module_range;
    assert(info.module(0, module_range) && module_range.begin == 0x102000 &&
           module_range.end == 0x103000);
    assert(!info.module(1, module_range));
    module.bytes[64] = 'x'; // Remove the only in-tag string terminator.
    assert(!module.parse(info));
}

void allocator_tests() {
    Fixture fixture;
    fixture.map({
        {0, 0x100000, 1},                // All low memory must be reserved.
        {0x100001, 0x10ffe, 1},          // Only fully covered pages: 101000..110000.
        {0x100001, 0x10ffe, 1},          // Duplicate RAM must not inflate the count.
        {0x105001, 1, 2},                // Even a one-byte reserved overlap wins.
        {0x108000, 0, 2},                // Empty ranges do not reserve anything.
        {physical_limit, 1ull << 32, 1}, // High RAM remains unmanaged.
    });
    fixture.module(0x107001, 0x108001); // Reserve two touched pages.
    fixture.finish();
    BootInfo boot;
    assert(fixture.parse(boot));
    PageAllocator allocator;
    assert(allocator.initialize(boot, {0x101000, 0x103001}, {0x104100, 0x104200}));
    assert(allocator.free_pages() == 8);
    assert(!allocator.release(0));
    assert(!allocator.release(0x102000));
    assert(!allocator.release(physical_limit));
    assert(!allocator.release(0x106000)); // Eligible, but never allocated.
    std::vector<uint64_t> allocated;
    while (const auto address = allocator.allocate()) {
        assert(address % page_size == 0);
        assert(address == 0x106000 || (address >= 0x109000 && address <= 0x10f000));
        for (auto previous : allocated)
            assert(previous != address);
        allocated.push_back(address);
    }
    assert(allocated.size() == 8 && allocator.free_pages() == 0);
    assert(allocator.managed_pages() == 8);
    assert(!allocator.allocate());
    assert(!allocator.release(allocated[0] + 1));
    for (auto address : allocated) {
        assert(allocator.release(address));
        assert(!allocator.release(address));
    }
    assert(allocator.free_pages() == 8);
    const auto reused = allocator.allocate();
    assert(reused != 0 && allocator.release(reused));
    Fixture clipped;
    clipped.map({{physical_limit - 4096, 1ull << 32, 1}});
    clipped.finish();
    assert(clipped.parse(boot));
    assert(allocator.initialize(boot, {0, 0}, {0, 0}));
    assert(allocator.free_pages() == 1);
    assert(allocator.allocate() == physical_limit - 4096);
    assert(!allocator.allocate());
    Fixture empty;
    empty.map({{0, 1ull << 32, 2}});
    empty.finish();
    assert(empty.parse(boot));
    assert(!allocator.initialize(boot, {0, 0}, {0, 0}));
    assert(!allocator.allocate());
}

void firmware_tests() {
    BootInfo info;
    Fixture f;
    f.map({{0, 0x9f000, 1},
           {0xa0000, 0x60000, 2},
           {0x100000, 0x100000, 1},
           {0x200000, 0x10000, 2},
           {0x210000, 0x10000, 3},
           {0x220000, 0x10000, 4},
           {0x228000, 1, 1},
           {0x210800, 0, 1}});
    f.acpi(14, 20);
    f.acpi(15, 36);
    f.finish();
    assert(f.parse(info));
    assert(info.acpi_rsdp().size == 36 && info.acpi_rsdp().data[0] == 15);
    assert(info.firmware({0xe0000, 0x100000}));
    assert(info.firmware({0x200000, 0x201000}));
    assert(info.firmware({0x210000, 0x211000}));
    assert(info.firmware({0x220000, 0x221000}));
    assert(!info.firmware({0xb8000, 0xb9000}));
    assert(!info.firmware({0x100000, 0x101000}));
    assert(!info.firmware({0x228000, 0x229000})); // Conflicting RAM overlap wins.
    assert(!info.firmware({0x300000, 0x301000}));
    assert(!info.firmware({0x210000, 0x210000}));
    Fixture old;
    old.map({{0, 0x100000, 1}});
    old.acpi(14, 20);
    old.finish();
    assert(old.parse(info) && info.acpi_rsdp().size == 20 && info.acpi_rsdp().data[0] == 14);
    Fixture duplicate;
    duplicate.map({{0, 0x100000, 1}});
    duplicate.acpi(15, 36);
    duplicate.acpi(15, 36);
    duplicate.finish();
    assert(!duplicate.parse(info) && !info.acpi_rsdp().data);
    Fixture short_tag;
    short_tag.map({{0, 0x100000, 1}});
    short_tag.acpi(15, 20);
    short_tag.finish();
    assert(!short_tag.parse(info));
}

// Expand real allocator metadata into separate host storage and verify
// that low-RAM ownership survives while high addresses become allocatable.
void expanded_allocator_tests() {
    constexpr uint64_t high = 1ull << 32;
    constexpr uint64_t limit = high + 0x20000;
    Fixture fixture;
    fixture.map({{0x100000, 0x100000, 1}, {high, 0x20000, 1}, {high + 0x8001, 1, 2}});
    fixture.finish();
    BootInfo boot;
    assert(fixture.parse(boot));
    assert(boot.ram_end() == limit);
    assert(boot.usable({high, high + 4096}));
    assert(!boot.usable({high, limit}));
    assert(!boot.usable({high, high}));
    PageAllocator allocator;
    assert(allocator.initialize(boot, {0x100000, 0x101000}, {0, 0}));
    const auto low = allocator.allocate();
    const auto before = allocator.free_pages();
    const auto bytes = PageAllocator::metadata_bytes(limit);
    std::vector<uint64_t> metadata(bytes / 8);
    assert(
        !allocator.expand(boot, {0x100000, 0x101000}, {0, 0}, metadata.data(), bytes - 1, limit));
    assert(allocator.limit() == physical_limit && allocator.free_pages() == before);
    assert(allocator.expand(boot, {0x100000, 0x101000}, {0, 0}, metadata.data(), bytes, limit));
    assert(allocator.free_pages() == before + 31);
    assert(!allocator.expand(boot, {0x100000, 0x101000}, {0, 0}, metadata.data(), bytes, limit));
    assert(allocator.release(low)); // Expansion retained ownership.
    const auto aligned = allocator.allocate(4, 4, high);
    assert(aligned == high && aligned % (4 * page_size) == 0);
    const auto count = allocator.free_pages();
    assert(!allocator.release(aligned, 5)); // Atomic rejection of a mixed run.
    assert(allocator.free_pages() == count);
    assert(allocator.release(aligned, 4));
    assert(!allocator.allocate(32, 1, high)); // Reserved overlap prevents a run.
    assert(!allocator.allocate(1, 3));
    assert(!allocator.allocate(SIZE_MAX));
    assert(!allocator.allocate(1, SIZE_MAX));
    assert(!allocator.allocate(1, 1, UINT64_MAX));
    assert(!allocator.allocate(1, 1, high, high));
    assert(!allocator.release(high, SIZE_MAX));
    assert(PageAllocator::metadata_bytes(direct_capacity + 1) == 0);
    uint64_t batch[32];
    const auto free_before = allocator.free_pages();
    assert(allocator.allocate_batch(batch, 33) == 0);
    assert(allocator.allocate_batch(batch, 32) == 32);
    const uint64_t duplicate[] = {batch[0], batch[0]};
    assert(!allocator.release_batch(duplicate, 2));
    assert(allocator.free_pages() == free_before - 32);
    assert(allocator.release_batch(batch, 32));
    assert(!allocator.release_batch(batch, 32));
    assert(allocator.free_pages() == free_before);
    std::vector<uint64_t> frames;
    while (const auto address = allocator.allocate(1, 1, high)) {
        assert(address != high + 0x8000 && address < limit);
        frames.push_back(address);
    }
    assert(frames.size() == 31);
    for (const auto address : frames)
        assert(allocator.release(address));
}

void aligned_extent_tests() {
    Fixture fixture;
    constexpr uint64_t base = 2ull << 20;
    fixture.map({{base, 3 * base, 1}, {base * 3 + 1024, 1, 2}});
    fixture.finish();
    BootInfo boot;
    assert(fixture.parse(boot));
    PageAllocator allocator;
    assert(allocator.initialize(boot, {}, {}));
    const auto before = allocator.free_pages();
    assert(before == 1535 && allocator.free_spans() == 2);
    assert(!allocator.try_folio(10));
    // An exact neighbor claim must never substitute another free extent.
    assert(!allocator.try_span_at(0) && !allocator.try_span_at(base + page_size));
    assert(!allocator.try_span_at(base * 3) && !allocator.try_span_at(UINT64_MAX - base + 1));
    assert(allocator.try_span_at(base * 2) && !allocator.try_span_at(base * 2));
    assert(allocator.free_pages() == before - 512 && allocator.free_spans() == 1);
    assert(allocator.try_span_at(base) && !allocator.try_folio(9));
    assert(allocator.release(base, 1024) && allocator.free_pages() == before);
    uint64_t prefix;
    {
        Folio reservation(9, allocator);
        assert(reservation && reservation.size() == 512 && !reservation.take(513));
        prefix = reservation.take(116);
        assert(prefix && reservation.physical() == prefix + 116 * page_size);
    }
    assert(allocator.free_pages() == before - 116);
    assert(allocator.release(prefix, 116) && allocator.free_spans() == 2);
    for (unsigned order = 0; order <= 9; ++order) {
        const size_t count = size_t(1) << order;
        std::vector<uint64_t> held;
        while (auto run = allocator.try_folio(order)) {
            assert(run >= base && run + count * page_size <= base * 4);
            assert(!(run % (count * page_size)));
            assert(run > base * 3 || run + count * page_size <= base * 3);
            held.push_back(run);
        }
        assert(held.size() == before / count);
        assert(allocator.free_spans() == 0 && allocator.free_pages() == before % count);
        for (auto run : held) {
            // Release in subranges, forcing eager splitting and coalescing.
            for (size_t i = 0; i < count; i += 2)
                assert(allocator.release(run + i * page_size));
            assert(!allocator.release(run, count));
            for (size_t i = 1; i < count; i += 2)
                assert(allocator.release(run + i * page_size));
        }
        assert(allocator.free_pages() == before && allocator.free_spans() == 2);
    }
    const auto boundary = base * 2 - 3 * page_size;
    assert(allocator.allocate(6, 1, boundary, boundary + 6 * page_size) == boundary);
    assert(!allocator.try_folio(9) && !allocator.free_spans());
    assert(allocator.release(boundary, 6) && allocator.free_spans() == 2);

    PageAllocator::Fragment source;
    assert(!allocator.isolate(source, SIZE_MAX, 512)); // The third extent has a firmware hole.
    assert(allocator.allocate(1, 1, base, base + page_size) == base);
    assert(allocator.isolate(source, SIZE_MAX, 1));
    assert(source.base == base && source.occupied[0] == 1);
    assert(allocator.free_pages() == before - 512);
    assert(!allocator.allocate(1, 1, base, base * 2));
    assert(!allocator.allocate(7, 1, base, base * 2));
    assert(!allocator.reopen(source) && allocator.free_pages() == before - 1);
    assert(allocator.isolate(source, SIZE_MAX, 1));
    assert(allocator.release(base) && allocator.free_pages() == before - 512);
    assert(!allocator.try_span_at(base));
    assert(allocator.reopen(source) && allocator.free_pages() == before);
    assert(allocator.free_spans() == 2 && !allocator.reopen(source));
}

// Use hosted threads against the production shard logic. Unique ownership
// and the final free count must survive parallel allocate/release traffic.
void sharded_concurrency_tests() {
    Fixture fixture;
    fixture.map({{0x100000, 64ull << 20, 1}});
    fixture.finish();
    BootInfo boot;
    assert(fixture.parse(boot));
    PageAllocator allocator;
    assert(allocator.initialize(boot, {0, 0}, {0, 0}));
    const auto before = allocator.free_pages();
    std::vector<std::atomic<unsigned>> owners((65ull << 20) / page_size);
    std::vector<std::thread> workers;
    for (unsigned cpu = 0; cpu < 8; ++cpu)
        workers.emplace_back([&, cpu] {
            for (unsigned round = 0; round < 1000; ++round) {
                constexpr size_t span = size_t{1} << PageAllocator::span_order;
                uint64_t frames[span];
                size_t count;
                bool contiguous = round % 11 == 0;
                if (round % 17 == 0) {
                    // Race exact claims against scattered and ordinary
                    // folio allocations, outside CPU-local test ranges.
                    const auto start = (16 + round % 2) * span * page_size;
                    if (!allocator.try_span_at(start))
                        continue;
                    contiguous = true;
                    count = span;
                    for (size_t i = 0; i < count; ++i)
                        frames[i] = start + i * page_size;
                } else if (contiguous) {
                    // This exact run straddles a 2-MiB shard boundary.
                    const auto begin = ((uint64_t(cpu) + 1) * (2ull << 20)) - 3 * page_size;
                    const auto base = allocator.allocate(7, 1, begin, begin + 7 * page_size);
                    if (!base)
                        continue; // A concurrent scattered refill may own part.
                    count = 7;
                    for (size_t i = 0; i < count; ++i)
                        frames[i] = base + i * page_size;
                } else if (round % 5 == 0) {
                    const auto order = round % 6;
                    count = size_t(1) << order;
                    const auto run = allocator.try_folio(order);
                    assert(run && !(run % (count * page_size)));
                    for (size_t i = 0; i < count; ++i)
                        frames[i] = run + i * page_size;
                } else if (round & 1) {
                    count = allocator.allocate_batch(frames, 32);
                    assert(count == 32);
                } else {
                    const auto begin = (uint64_t(cpu) + 1) * (2ull << 20);
                    frames[0] = allocator.allocate(1, 1, begin, begin + (2ull << 20));
                    assert(frames[0]);
                    count = 1;
                }
                for (size_t i = 0; i < count; ++i) {
                    unsigned empty = 0;
                    assert(owners[frames[i] / page_size].compare_exchange_strong(empty, cpu + 1));
                }
                std::this_thread::yield();
                for (size_t i = 0; i < count; ++i)
                    assert(owners[frames[i] / page_size].exchange(0) == cpu + 1);
                if (contiguous)
                    assert(allocator.release(frames[0], count));
                else
                    assert(allocator.release_batch(frames, count));
            }
        });
    for (auto& worker : workers)
        worker.join();
    assert(allocator.free_pages() == before);
    // A mixed-shard invalid batch must not release any of its valid members.
    const auto a = allocator.allocate(1, 1, 2ull << 20, 4ull << 20);
    const auto b = allocator.allocate(1, 1, 4ull << 20, 6ull << 20);
    assert(a && b);
    const uint64_t invalid[] = {a, b, b};
    assert(!allocator.release_batch(invalid, 3) && allocator.free_pages() == before - 2);
    assert(allocator.release_batch(invalid, 2) && allocator.free_pages() == before);
}

}

int main() {
    parser_tests();
    relocation_tests();
    efi_tests();
    firmware_tests();
    firmware_memory_tests();
    reserved_dma_tests();
    allocator_tests();
    expanded_allocator_tests();
    aligned_extent_tests();
    sharded_concurrency_tests();
    std::puts(
        "PASS: boot map validation, reservations, allocator exhaustion, reuse and concurrent shards");
}

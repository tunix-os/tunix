// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/memory.hpp>

namespace kernel::memory {
namespace {
// Byte reads also support unaligned, externally supplied data without aliasing UB.
uint32_t u32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

uint64_t u64(const uint8_t* p) {
    return u32(p) | uint64_t(u32(p + 4)) << 32;
}

bool overlaps(Range a, Range b) {
    return a.begin < b.end && b.begin < a.end;
}
}

// Treat Multiboot tags as untrusted byte ranges. Publish the borrowed view
// only after a valid final tag and a complete memory map have been checked.
bool BootInfo::parse(const void* data, size_t available) {
    data_ = map_ = efi_map_ = nullptr;
    size_ = 0;
    framebuffer_ = {};
    efi_ = false;
    if (!data || available < 16)
        return false;
    const auto* bytes = static_cast<const uint8_t*>(data);
    const size_t total = u32(bytes);
    if (total < 16 || total > available || (total & 7) || u32(bytes + 4))
        return false;
    const uint8_t* map = nullptr;
    const uint8_t* efi_map = nullptr;
    bool old_acpi = false, new_acpi = false, efi = false;
    Framebuffer framebuffer;
    for (size_t offset = 8; offset <= total - 8;) {
        const auto* tag = bytes + offset;
        const auto type = u32(tag);
        const size_t size = u32(tag + 4);
        if (size < 8 || size > total - offset)
            return false;
        if (type == 0) {
            if (size != 8 || offset + 8 != total || !map)
                return false;
            data_ = bytes;
            map_ = map;
            efi_map_ = efi_map;
            size_ = total;
            framebuffer_ = framebuffer;
            efi_ = efi;
            return true;
        }
        if (type == 18) // EFI boot services must already be terminated by GRUB.
            return false;
        if (type == 17) {
            // EFI descriptors can grow; consume the version-1 prefix using
            // the loader-provided stride, never a compiler structure layout.
            if (efi_map || size < 16 || u32(tag + 8) < 40 || u32(tag + 12) != 1) {
                return false;
            }
            const size_t stride = u32(tag + 8);
            if ((size - 16) % stride) {
                return false;
            }
            for (size_t i = 16; i < size; i += stride) {
                const auto base = u64(tag + i + 8), pages = u64(tag + i + 24);
                if (base % page_size || !pages || pages > (UINT64_MAX - base) / page_size) {
                    return false;
                }
            }
            efi_map = tag;
            efi = true;
        }
        if (type == 11 || type == 12) {
            if (size != (type == 11 ? 12u : 16u))
                return false;
            efi = true;
        }
        if (type == 8) {
            if (framebuffer.bytes || size < 32)
                return false;
            auto& f = framebuffer;
            f.address = u64(tag + 8);
            f.pitch = u32(tag + 16);
            f.width = u32(tag + 20);
            f.height = u32(tag + 24);
            f.bpp = tag[28];
            f.type = tag[29];
            f.bytes = uint64_t(f.pitch) * f.height;
            // Include the offset of an unaligned aperture in its virtual extent.
            const auto aperture = kernel_link_base - framebuffer_base - (f.address % page_size);
            if (!f.bytes || f.bytes > aperture || !f.address || f.address > UINT64_MAX - f.bytes)
                return false;
            if (f.type == 1) {
                if (size < 38 || (f.bpp != 24 && f.bpp != 32) || f.width < 640 || f.height < 400 ||
                    f.address < 0x100000 || uint64_t(f.width) * (f.bpp / 8) > f.pitch)
                    return false;
                f.red_position = tag[32];
                f.red_bits = tag[33];
                f.green_position = tag[34];
                f.green_bits = tag[35];
                f.blue_position = tag[36];
                f.blue_bits = tag[37];
                uint32_t mask = 0;
                for (unsigned i = 0; i < 3; ++i) {
                    const auto position = tag[32 + i * 2], bits = tag[33 + i * 2];
                    if (!bits || bits > 8 || position + bits > f.bpp)
                        return false;
                    const uint32_t channel = ((1u << bits) - 1) << position;
                    if (channel & mask)
                        return false;
                    mask |= channel;
                }
            } else if (f.type != 2 || f.address != 0xb8000 || f.bpp != 16 || f.width != 80 ||
                       f.height != 25 || f.pitch != 160) {
                return false; // Indexed graphics and nonstandard text modes are unsupported.
            }
        }
        if (type == 6) {
            if (map || size < 16 || u32(tag + 8) < 24 || u32(tag + 12) != 0)
                return false;
            const size_t stride = u32(tag + 8);
            if ((size - 16) % stride)
                return false;
            for (size_t i = 16; i < size; i += stride) {
                const uint64_t base = u64(tag + i), length = u64(tag + i + 8);
                if (length > UINT64_MAX - base)
                    return false;
            }
            map = tag;
        }
        if (type == 3) {
            if (size < 17 || u32(tag + 8) > u32(tag + 12))
                return false;
            bool terminated = false;
            for (size_t i = 16; i < size; ++i)
                terminated |= tag[i] == 0;
            if (!terminated)
                return false;
        }
        if (type == 14 || type == 15) {
            bool& seen = type == 14 ? old_acpi : new_acpi;
            if (seen || size < (type == 14 ? 28u : 44u))
                return false;
            seen = true;
        }
        offset += (size + 7) & ~size_t(7);
    }
    return false;
}

bool BootInfo::argument(const char* name, ByteView& value) const {
    ByteView found;
    size_t key_bytes = 0;
    while (name[key_bytes])
        ++key_bytes;
    bool seen = false;
    for (size_t offset = 8; offset < size_;) {
        const auto* tag = data_ + offset;
        const size_t length = u32(tag + 4);
        offset += (length + 7) & ~size_t(7);
        if (u32(tag) != 1)
            continue;
        if (seen || length < 9 || tag[length - 1])
            return false;
        seen = true;
        for (size_t p = 8; p < length - 1;) {
            if (tag[p] == ' ' || tag[p] == '\t') {
                ++p;
                continue;
            }
            const size_t start = p;
            while (p < length - 1 && tag[p] != ' ' && tag[p] != '\t') {
                if (!tag[p++])
                    return false;
            }
            if (p - start <= key_bytes || tag[start + key_bytes] != '=')
                continue;
            size_t match = 0;
            while (match < key_bytes && tag[start + match] == uint8_t(name[match]))
                ++match;
            if (match != key_bytes)
                continue;
            const size_t bytes = p - start - key_bytes - 1;
            if (found.data || !bytes)
                return false;
            found = {tag + start + key_bytes + 1, bytes};
        }
    }
    value = found;
    return true;
}

bool BootInfo::root_source(char* output, size_t capacity) const {
    if (!capacity || !output)
        return false;
    *output = 0;
    ByteView locator;
    if (!argument("root", locator) || locator.size >= capacity)
        return false;
    if (locator.size)
        __builtin_memcpy(output, locator.data, locator.size);
    output[locator.size] = 0;
    return true;
}

// Prefer the extended RSDP tag when both versions are present. The view
// borrows loader storage; the ACPI parser performs checksum validation.
ByteView BootInfo::acpi_rsdp() const {
    ByteView old;
    for (size_t offset = 8; offset < size_;) {
        const auto* tag = data_ + offset;
        const size_t size = u32(tag + 4);
        if (u32(tag) == 15)
            return {tag + 8, size - 8};
        if (u32(tag) == 14)
            old = {tag + 8, size - 8};
        offset += (size + 7) & ~size_t(7);
    }
    return old;
}

size_t BootInfo::region_count() const {
    return map_ ? (u32(map_ + 4) - 16) / u32(map_ + 8) : 0;
}

Range BootInfo::region(size_t index, uint32_t& type) const {
    if (index >= region_count()) {
        type = 0;
        return {0, 0};
    }
    const auto* entry = map_ + 16 + index * u32(map_ + 8);
    type = u32(entry + 16);
    const auto base = u64(entry);
    return {base, base + u64(entry + 8)};
}

bool BootInfo::module(size_t index, Range& range) const {
    range = {};
    for (size_t offset = 8; offset < size_;) {
        const auto* tag = data_ + offset;
        if (u32(tag) == 3 && index-- == 0) {
            range = {u32(tag + 8), u32(tag + 12)};
            return true;
        }
        offset += (size_t(u32(tag + 4)) + 7) & ~size_t(7);
    }
    return false;
}

bool BootInfo::overlaps_module(Range range) const {
    for (size_t offset = 8; offset < size_;) {
        const auto* tag = data_ + offset;
        if (u32(tag) == 3 && u32(tag + 8) != u32(tag + 12) &&
            overlaps(range, {u32(tag + 8), u32(tag + 12)}))
            return true;
        offset += (size_t(u32(tag + 4)) + 7) & ~size_t(7);
    }
    return false;
}
}

namespace kernel::memory {

// A containing usable range is insufficient if any reserved range overlaps.
// This conservative rule handles contradictory loader memory-map entries.
bool BootInfo::usable(Range range) const {
    if (range.begin >= range.end || overlaps_framebuffer(range))
        return false;
    bool covered = false;
    for (size_t i = 0; i < region_count(); ++i) {
        uint32_t type;
        const auto region = this->region(i, type);
        if (type == 1 && region.begin <= range.begin && region.end >= range.end)
            covered = true;
        if (type != 1 && region.begin != region.end && region.begin < range.end &&
            range.begin < region.end)
            return false;
    }
    return covered;
}

uint64_t BootInfo::relocate(Range image, Range info, uint64_t loaded_end, uint64_t random) const {
    constexpr uint64_t span = 2ull << 20;
    if (image.begin >= image.end || image.end > loaded_end || loaded_end >= boot_address_limit ||
        (efi_ && !efi_map_))
        return 0;

    auto allowed = [&](Range candidate) {
        if (candidate.begin < loaded_end || overlaps(candidate, info) || !usable(candidate) ||
            overlaps_module(candidate))
            return false;
        if (!efi_map_)
            return true;
        // Require conventional DRAM in both maps. Reject partial coverage,
        // overlapping descriptors and EFI runtime or access restrictions.
        bool found = false;
        const size_t size = u32(efi_map_ + 4), stride = u32(efi_map_ + 8);
        for (size_t i = 16; i < size; i += stride) {
            const auto* desc = efi_map_ + i;
            const auto base = u64(desc + 8);
            const Range entry{base, base + u64(desc + 24) * page_size};
            if (!overlaps(entry, candidate))
                continue;
            const auto attributes = u64(desc + 32);
            if (found || u32(desc) != 7 || entry.begin > candidate.begin ||
                entry.end < candidate.end || !(attributes & 8) ||
                (attributes & ((1ull << 63) | 0x20000 | 0x3000)))
                return false;
            found = true;
        }
        return found;
    };

    // Count actual placements, including holes. A second pass needs no allocation
    // and cannot leave a small guest spinning on rejection sampling.
    size_t count = 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (uint64_t delta = span; delta <= boot_address_limit - image.end; delta += span) {
            if (!allowed({image.begin + delta, image.end + delta}))
                continue;
            if (!pass)
                ++count;
            else if (!random--)
                return delta;
        }
        if (!count)
            break;
        random %= count;
    }
    return 0;
}

// Allow only firmware-designated regions. Usable allocator RAM and the
// legacy low-memory device area must not be read as arbitrary ACPI tables.
bool BootInfo::firmware(Range range) const {
    if (range.begin >= range.end || range.begin < 0xe0000)
        return false;
    bool covered = false;
    for (size_t i = 0; i < region_count(); ++i) {
        uint32_t type;
        const auto entry = region(i, type);
        if (entry.begin == entry.end || !overlaps(entry, range))
            continue;
        // E820 often labels ACPI tables merely reserved (not reclaimable).
        // The ACPI reader supplies the addresses; this is not a RAM/MMIO probe.
        if (type != 2 && type != 3 && type != 4)
            return false;
        if (entry.begin <= range.begin && entry.end >= range.end)
            covered = true;
    }
    return covered;
}

bool BootInfo::firmware_memory(Range range, FirmwareMemory& output) const {
    output = {};
    if (!map_ || range.begin < 0x100000 || range.begin >= range.end || range.begin % page_size ||
        range.end % page_size || overlaps_module(range) || overlaps_framebuffer(range)) {
        return false;
    }
    bool found = false;
    uint32_t kind = 0;
    for (size_t i = 0; i < region_count(); ++i) {
        uint32_t type;
        const auto entry = region(i, type);
        if (entry.begin == entry.end || !overlaps(entry, range)) {
            continue;
        }
        if ((type != 2 && type != 3 && type != 4) || entry.begin > range.begin ||
            entry.end < range.end || (found && kind != type)) {
            return false;
        }
        found = true;
        kind = type;
    }
    // Unlisted device apertures are UC. Reserved memory without a known RAM
    // type is UC too. BIOS ACPI reclaim/NVS is firmware RAM, never allocator RAM.
    FirmwareMemory policy{!efi_ && (kind == 3 || kind == 4), true, kind == 4};
    bool described = false;
    if (efi_map_) {
        const size_t size = u32(efi_map_ + 4), stride = u32(efi_map_ + 8);
        for (size_t i = 16; i < size; i += stride) {
            const auto* descriptor = efi_map_ + i;
            const auto base = u64(descriptor + 8);
            const Range entry{base, base + u64(descriptor + 24) * page_size};
            if (!overlaps(entry, range)) {
                continue;
            }
            const auto type = u32(descriptor);
            const auto attributes = u64(descriptor + 32);
            // Reserved, runtime data, ACPI reclaim/NVS and MMIO only. Code,
            // conventional/loader/boot-services RAM and port-space descriptors
            // cannot become writable firmware aliases through this interface.
            if ((type != 0 && type != 6 && type != 9 && type != 10 && type != 11) ||
                entry.begin > range.begin || entry.end < range.end ||
                (attributes & 0x2000)) { // EFI_MEMORY_RP
                return false;
            }
            const auto cache = attributes & 0x1f;
            if (cache && !(cache & (1u | 8u))) { // UC or WB supported by our PAT policy.
                return false;
            }
            // MMIO registers need UC when the descriptor offers both UC and WB.
            // Other firmware regions retain their existing WB preference.
            const bool write_back = (cache & 8u) && !(type == 11 && (cache & 1u));
            const FirmwareMemory candidate{write_back, !(attributes & (0x1000 | 0x20000)),
                                           type == 10};
            if (described &&
                (candidate.write_back != policy.write_back ||
                 candidate.writable != policy.writable || candidate.nvs != policy.nvs)) {
                return false;
            }
            policy = candidate;
            described = true;
        }
    }
    output = policy;
    return true;
}

bool BootInfo::reserved_dma_memory(Range range) const {
    if (!map_ || !efi_map_ || range.begin < 0x100000 || range.begin >= range.end ||
        range.begin % page_size || range.end % page_size || overlaps_module(range) ||
        overlaps_framebuffer(range))
        return false;

    // Require one containing descriptor in each map. This deliberately refuses
    // split descriptions until their ownership/cache boundaries are reviewed.
    // Check every overlap: a containing reserved record cannot hide usable RAM.
    bool covered = false;
    for (size_t i = 0; i < region_count(); ++i) {
        uint32_t type;
        const auto entry = region(i, type);
        if (entry.begin == entry.end || !overlaps(entry, range))
            continue;
        if (type != 2 || entry.begin > range.begin || entry.end < range.end)
            return false;
        covered = true;
    }
    if (!covered)
        return false;

    covered = false;
    const size_t size = u32(efi_map_ + 4), stride = u32(efi_map_ + 8);
    for (size_t i = 16; i < size; i += stride) {
        const auto* descriptor = efi_map_ + i;
        const auto base = u64(descriptor + 8);
        const Range entry{base, base + u64(descriptor + 24) * page_size};
        if (entry.begin == entry.end || !overlaps(entry, range))
            continue;
        const auto attributes = u64(descriptor + 32);
        // EFI reserved only; runtime, ACPI, conventional RAM and MMIO never
        // acquire graphics DMA access merely because E820 calls them reserved.
        // Preserve firmware read/write restrictions and runtime ownership.
        if (u32(descriptor) != 0 || entry.begin > range.begin || entry.end < range.end ||
            (attributes & (0x8000000000000000ull | 0x20000 | 0x2000 | 0x1000)))
            return false;
        covered = true;
    }
    return covered;
}

uint64_t BootInfo::ram_end() const {
    uint64_t end = 0;
    for (size_t i = 0; i < region_count(); ++i) {
        uint32_t type;
        const auto range = region(i, type);
        if (type == 1 && range.begin < range.end && range.end > end)
            end = range.end;
    }
    return end;
}
}

namespace kernel::memory {
bool BootInfo::overlaps_framebuffer(Range range) const {
    // Reserve whole backing pages, including padding before an unaligned base.
    // Compare inclusive page indexes to avoid overflow when rounding the end.
    return framebuffer_.bytes && range.begin < range.end &&
           range.begin / page_size <= (framebuffer_.address + framebuffer_.bytes - 1) / page_size &&
           framebuffer_.address / page_size <= (range.end - 1) / page_size;
}

uint64_t BootInfo::ap_page(Range kernel, Range info) const {
    // Low memory is excluded from the general allocator. Select one free page
    // below the EBDA/VGA area, retaining all loader and firmware reservations.
    for (uint64_t address = 0x1000; address < 0x90000; address += page_size) {
        const Range candidate{address, address + page_size};
        if (usable(candidate) && !overlaps(candidate, kernel) && !overlaps(candidate, info) &&
            !overlaps_module(candidate))
            return address;
    }
    return 0;
}
}

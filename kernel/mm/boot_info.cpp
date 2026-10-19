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
    data_ = map_ = nullptr;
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
            size_ = total;
            framebuffer_ = framebuffer;
            efi_ = efi;
            return true;
        }
        if (type == 18) // EFI boot services must already be terminated by GRUB.
            return false;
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
            if (!f.bytes || f.bytes > framebuffer_limit || !f.address ||
                f.address > UINT64_MAX - f.bytes)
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

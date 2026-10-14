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
    if (!data || available < 16)
        return false;
    const auto* bytes = static_cast<const uint8_t*>(data);
    const size_t total = u32(bytes);
    if (total < 16 || total > available || (total & 7) || u32(bytes + 4))
        return false;
    const uint8_t* map = nullptr;
    bool old_acpi = false, new_acpi = false;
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
            return true;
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
    if (range.begin >= range.end)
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

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block.hpp>
#include <kernel/fat32.hpp>
#include <tunix/abi.h>

namespace kernel::fat32 {
namespace {
uint16_t u16(const uint8_t* p) {
    return uint16_t(p[0]) | uint16_t(p[1]) << 8;
}

uint32_t u32(const uint8_t* p) {
    return u16(p) | uint32_t(u16(p + 2)) << 16;
}

bool zero(const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i])
            return false;
    return true;
}

bool forbidden(uint32_t c) {
    return c < 32 || c == 127 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
           c == '"' || c == '<' || c == '>' || c == '|';
}

long utf8(char* out, unsigned& used, unsigned limit, uint32_t c) {
    if (forbidden(c) || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff))
        return -TU_EIO;
    const unsigned n = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    if (used + n > limit)
        return -TU_ENAMETOOLONG;
    if (n == 1)
        out[used++] = char(c);
    else {
        out[used++] = char((n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0) | (c >> (6 * (n - 1))));
        for (unsigned i = n - 1; i; --i)
            out[used++] = char(0x80 | ((c >> (6 * (i - 1))) & 63));
    }
    out[used] = 0;
    return 0;
}

// Fixed CP437 decoding for legacy short names; no locale-dependent tables.
constexpr uint16_t cp437[128] = {
    0x00c7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7, 0x00ea, 0x00eb, 0x00e8, 0x00ef,
    0x00ee, 0x00ec, 0x00c4, 0x00c5, 0x00c9, 0x00e6, 0x00c6, 0x00f4, 0x00f6, 0x00f2, 0x00fb, 0x00f9,
    0x00ff, 0x00d6, 0x00dc, 0x00a2, 0x00a3, 0x00a5, 0x20a7, 0x0192, 0x00e1, 0x00ed, 0x00f3, 0x00fa,
    0x00f1, 0x00d1, 0x00aa, 0x00ba, 0x00bf, 0x2310, 0x00ac, 0x00bd, 0x00bc, 0x00a1, 0x00ab, 0x00bb,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557,
    0x255d, 0x255c, 0x255b, 0x2510, 0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f,
    0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559,
    0x2558, 0x2552, 0x2553, 0x256b, 0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580,
    0x03b1, 0x00df, 0x0393, 0x03c0, 0x03a3, 0x03c3, 0x00b5, 0x03c4, 0x03a6, 0x0398, 0x03a9, 0x03b4,
    0x221e, 0x03c6, 0x03b5, 0x2229, 0x2261, 0x00b1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00f7, 0x2248,
    0x00b0, 0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2, 0x25a0, 0x00a0,
};

// NT short-name lowercase flags also apply to the fixed OEM alphabet.
constexpr uint16_t cp437_lower[128] = {
    0x00e7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7, 0x00ea, 0x00eb, 0x00e8, 0x00ef,
    0x00ee, 0x00ec, 0x00e4, 0x00e5, 0x00e9, 0x00e6, 0x00e6, 0x00f4, 0x00f6, 0x00f2, 0x00fb, 0x00f9,
    0x00ff, 0x00f6, 0x00fc, 0x00a2, 0x00a3, 0x00a5, 0x20a7, 0x0192, 0x00e1, 0x00ed, 0x00f3, 0x00fa,
    0x00f1, 0x00f1, 0x00aa, 0x00ba, 0x00bf, 0x2310, 0x00ac, 0x00bd, 0x00bc, 0x00a1, 0x00ab, 0x00bb,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557,
    0x255d, 0x255c, 0x255b, 0x2510, 0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f,
    0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559,
    0x2558, 0x2552, 0x2553, 0x256b, 0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580,
    0x03b1, 0x00df, 0x03b3, 0x03c0, 0x03c3, 0x03c3, 0x00b5, 0x03c4, 0x03c6, 0x03b8, 0x03c9, 0x03b4,
    0x221e, 0x03c6, 0x03b5, 0x2229, 0x2261, 0x00b1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00f7, 0x2248,
    0x00b0, 0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2, 0x25a0, 0x00a0,
};

long short_name(const uint8_t* raw, char* out) {
    unsigned used = 0;
    for (unsigned part = 0; part < 2; ++part) {
        const unsigned start = part ? 8 : 0, length = part ? 3 : 8;
        unsigned end = start + length;
        while (end > start && raw[end - 1] == ' ')
            --end;
        if (!part && end == start)
            return -TU_EIO;
        if (part && end > start)
            out[used++] = '.';
        for (unsigned i = start; i < end; ++i) {
            uint32_t c = raw[i];
            if (!i && c == 5)
                c = 0xe5;
            if (c == ' ' || c == '.' || c == '+' || c == ',' || c == ';' || c == '=' || c == '[' ||
                c == ']')
                return -TU_EIO;
            if (c >= 128)
                c = (raw[12] & (part ? 0x10 : 8)) ? cp437_lower[c - 128] : cp437[c - 128];
            else if ((raw[12] & (part ? 0x10 : 8)) && c >= 'A' && c <= 'Z')
                c += 32;
            if (const auto error = utf8(out, used, 39, c))
                return error;
        }
    }
    out[used] = 0;
    return 0;
}

uint8_t checksum(const uint8_t* p) {
    uint8_t value = 0;
    for (unsigned i = 0; i < 11; ++i)
        value = uint8_t((value >> 1) | (value << 7)) + p[i];
    return value;
}

long long_name(const Volume::Cursor& cursor, char* out) {
    unsigned used = 0, length = 0;
    bool ended = false;
    for (unsigned i = 0; i < cursor.units; ++i) {
        uint32_t c = cursor.long_name[i];
        if (ended) {
            if (c != 0xffff)
                return -TU_EIO;
            continue;
        }
        if (!c) {
            ended = true;
            continue;
        }
        if (++length > 255 || c == 0xffff)
            return -TU_EIO;
        if (c >= 0xd800 && c <= 0xdbff) {
            if (i + 1 == cursor.units)
                return -TU_EIO;
            const auto low = cursor.long_name[++i];
            if (low < 0xdc00 || low > 0xdfff || ++length > 255)
                return -TU_EIO;
            c = 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
        }
        if (const auto error = utf8(out, used, name_limit, c))
            return error;
    }
    if (!used || out[used - 1] == '.' || out[used - 1] == ' ')
        return -TU_EIO;
    return 0;
}
}

long Volume::bytes(uint64_t offset, void* output, size_t count) const {
    if (!reader_.read || offset > bytes_ || count > bytes_ - offset)
        return -TU_EIO;
    return reader_.read(reader_.context, offset, output, count) ? 0 : -TU_EIO;
}

uint64_t Volume::address(uint32_t cluster) const {
    return data_ + uint64_t(cluster - 2) * cluster_bytes_;
}

long Volume::link(uint32_t cluster, uint32_t& next) const {
    if (cluster >= clusters_ + 2)
        return -TU_EIO;
    uint8_t raw[4];
    if (auto error = bytes(fat_ + uint64_t(active_) * fat_bytes_ + uint64_t(cluster) * 4, raw, 4))
        return error;
    const auto value = u32(raw) & 0x0fffffff;
    if (mirrored_) {
        for (unsigned i = 1; i < fats_; ++i) {
            if (auto error = bytes(fat_ + uint64_t(i) * fat_bytes_ + uint64_t(cluster) * 4, raw, 4))
                return error;
            if ((u32(raw) & 0x0fffffff) != value)
                return -TU_EIO;
        }
    }
    if (cluster >= 2 && value < 0x0ffffff8 &&
        (value < 2 || value >= clusters_ + 2 || value >= 0x0ffffff0))
        return -TU_EIO;
    next = value >= 0x0ffffff8 ? 0 : value;
    return 0;
}

long Volume::chain(uint32_t first, uint32_t limit, uint32_t& count) const {
    if (first < 2 || first >= clusters_ + 2)
        return -TU_EIO;
    uint32_t current = first, anchor = first, power = 1, span = 0, total = 0;
    while (current) {
        if (++total > limit || total > clusters_)
            return -TU_EIO;
        uint32_t next;
        if (const auto error = link(current, next))
            return error;
        if (next && next == anchor)
            return -TU_EIO;
        if (++span == power) {
            anchor = next;
            power *= 2;
            span = 0;
        }
        current = next;
    }
    count = total;
    return 0;
}

long Volume::open(partition::Reader reader) {
    if (reader_.read)
        return -TU_EBUSY;
    if (!reader.read || !block::supported_sector_bytes(reader.sector_bytes) || !reader.sectors ||
        reader.sectors > UINT64_MAX / reader.sector_bytes)
        return -TU_EINVAL;
    Volume candidate;
    candidate.reader_ = reader;
    candidate.bytes_ = reader.sectors * reader.sector_bytes;
    uint8_t boot[512];
    if (candidate.bytes(0, boot, sizeof(boot)))
        return -TU_EIO;
    const auto sector = u16(boot + 11), reserved = u16(boot + 14), flags = u16(boot + 40);
    const uint32_t spc = boot[13], fats = boot[16], total = u32(boot + 32),
                   fat_sectors = u32(boot + 36);
    if (boot[510] != 0x55 || boot[511] != 0xaa || sector != reader.sector_bytes || !spc ||
        (spc & (spc - 1)) || uint64_t(spc) * sector > 32768 || !reserved || !fats || fats > 2 ||
        u16(boot + 17) || u16(boot + 19) || u16(boot + 22) || !fat_sectors || !total ||
        total > reader.sectors || (boot[21] != 0xf0 && boot[21] < 0xf8))
        return -TU_EINVAL;
    if (u16(boot + 42) || (flags & 0xff70) || !zero(boot + 52, 12))
        return -TU_ENOTSUP;
    const uint64_t first_data = reserved + uint64_t(fats) * fat_sectors;
    if (first_data >= total)
        return -TU_EINVAL;
    const uint64_t clusters = (total - first_data) / spc;
    if (clusters < 65525 || clusters > 0x0fffffee ||
        (clusters + 2) * 4 > uint64_t(fat_sectors) * sector)
        return -TU_EINVAL;
    candidate.bytes_ = uint64_t(total) * sector;
    candidate.fat_ = uint64_t(reserved) * sector;
    candidate.data_ = first_data * sector;
    candidate.fat_bytes_ = uint64_t(fat_sectors) * sector;
    candidate.cluster_bytes_ = spc * sector;
    candidate.clusters_ = clusters;
    candidate.root_ = u32(boot + 44);
    candidate.fats_ = fats;
    candidate.mirrored_ = !(flags & 0x80);
    candidate.active_ = candidate.mirrored_ ? 0 : flags & 15;
    if (candidate.active_ >= fats)
        return -TU_EINVAL;
    const auto info = u16(boot + 48), backup = u16(boot + 50);
    if ((info != 0xffff && (!info || info >= reserved)) ||
        (backup && backup != 0xffff && backup >= reserved))
        return -TU_EINVAL;
    if (backup && backup != 0xffff) {
        uint8_t copy[512];
        if (candidate.bytes(uint64_t(backup) * sector, copy, sizeof(copy)))
            return -TU_EIO;
        for (unsigned i = 11; i < 90; ++i)
            if (copy[i] != boot[i])
                return -TU_EIO;
        if (copy[510] != 0x55 || copy[511] != 0xaa)
            return -TU_EIO;
    }
    uint32_t value;
    // Reserved FAT entries encode the media byte and clean/no-hard-error bits.
    // Read raw words here: link() deliberately collapses EOC to zero.
    for (unsigned i = 0; i < fats; ++i) {
        if (!candidate.mirrored_ && i != candidate.active_)
            continue;
        uint8_t entries[8];
        if (candidate.bytes(candidate.fat_ + uint64_t(i) * candidate.fat_bytes_, entries, 8))
            return -TU_EIO;
        if ((u32(entries) & 0x0fffffff) != (0x0fffff00u | boot[21]) ||
            (u32(entries + 4) & 0x0fffffff) < 0x0ffffff8)
            return -TU_EIO;
    }
    if (const auto error =
            candidate.chain(candidate.root_, directory_bytes / candidate.cluster_bytes_, value))
        return error;
    *this = candidate;
    return 0;
}

Entry Volume::root() const {
    Entry entry;
    entry.identity = 1;
    entry.cluster = root_;
    entry.attributes = 0x10;
    return entry;
}

long Volume::validate(const Entry& file, uint32_t& count) const {
    if (!reader_.read || (file.directory() && file.size))
        return -TU_EIO;
    if (!file.cluster) {
        if (file.directory() || file.size)
            return -TU_EIO;
        count = 0;
        return 0;
    }
    const auto limit = file.directory()
                           ? directory_bytes / cluster_bytes_
                           : (maximum_file_bytes + cluster_bytes_ - 1) / cluster_bytes_;
    if (auto error = chain(file.cluster, uint32_t(limit), count))
        return error;
    return uint64_t(count) * cluster_bytes_ < file.size ? -TU_EIO : 0;
}

long Volume::layout(const Entry& node, uint64_t page, file_pages::Layout& result) const {
    result = {};
    if (page > UINT64_MAX / 4096 || page * 4096 >= node.size)
        return -TU_EINVAL;
    uint32_t cluster = node.cluster;
    const auto first = page * 4096 / cluster_bytes_;
    if (first >= clusters_)
        return -TU_EIO;
    for (uint64_t i = 0; i < first; ++i)
        if (auto error = link(cluster, cluster))
            return error;
    unsigned offset = 0, within = (page * 4096) % cluster_bytes_;
    while (offset < 4096 && page * 4096 + offset < node.size) {
        if (cluster < 2 || cluster >= clusters_ + 2)
            return -TU_EIO;
        const auto bytes =
            cluster_bytes_ - within < 4096 - offset ? cluster_bytes_ - within : 4096 - offset;
        result.extents[result.count++] = {address(cluster) + within, offset, bytes};
        offset += bytes;
        within = 0;
        if (offset < 4096 && page * 4096 + offset < node.size)
            if (auto error = link(cluster, cluster))
                return error;
    }
    return 0;
}

long Volume::read(const Entry& file, uint64_t offset, void* out, size_t count,
                  ReadCursor* hint) const {
    if (!reader_.read)
        return -TU_EINVAL;
    if (file.directory())
        return -TU_EISDIR;
    if ((!out && count) || offset > file.size || count > file.size - offset)
        return -TU_EINVAL;
    if (!count)
        return 0;
    uint32_t cluster = file.cluster;
    uint32_t index = 0;
    const auto wanted = uint32_t(offset / cluster_bytes_);
    if (hint && hint->identity == file.identity && hint->cluster >= 2 &&
        hint->cluster < clusters_ + 2 && hint->index <= wanted) {
        cluster = hint->cluster;
        index = hint->index;
    }
    // Entries must be validated once before being published by the backend.
    for (; index < wanted; ++index) {
        if (auto error = link(cluster, cluster))
            return error;
        if (!cluster)
            return -TU_EIO;
    }
    auto* target = static_cast<uint8_t*>(out);
    uint32_t within = offset % cluster_bytes_;
    while (count) {
        if (cluster < 2 || cluster >= clusters_ + 2)
            return -TU_EIO;
        size_t amount = count < cluster_bytes_ - within ? count : cluster_bytes_ - within;
        uint32_t last = cluster, last_index = index;
        while (amount < count && amount < 65536) {
            uint32_t next;
            if (auto error = link(last, next))
                return error;
            if (next != last + 1)
                break;
            const auto room = count - amount < 65536 - amount ? count - amount : 65536 - amount;
            if (room < cluster_bytes_ && room < count - amount)
                break; // A capped run must not skip the remainder of its last cluster.
            amount += room < cluster_bytes_ ? room : cluster_bytes_;
            last = next;
            ++last_index;
        }
        if (auto error = bytes(address(cluster) + within, target, amount))
            return error;
        if (hint)
            *hint = {file.identity, last, last_index};
        target += amount;
        count -= amount;
        within = 0;
        cluster = last;
        index = last_index;
        if (count) {
            if (auto error = link(cluster, cluster))
                return error;
            if (!cluster)
                return -TU_EIO;
            ++index;
        }
    }
    return 0;
}

long Volume::begin(const Entry& directory, Cursor& output) const {
    if (!directory.directory())
        return -TU_ENOTDIR;
    uint32_t count;
    if (auto error = validate(directory, count))
        return error;
    Cursor cursor;
    cursor.cluster = directory.cluster;
    cursor.remaining = count;
    output = cursor;
    return 0;
}

long Volume::next(Cursor& cursor, Entry& output) const {
    while (!cursor.ended) {
        if (!cursor.remaining) {
            cursor.ended = true;
            return cursor.units ? -TU_EIO : 0;
        }
        if (cursor.within == cluster_bytes_) {
            --cursor.remaining;
            if (!cursor.remaining)
                continue;
            if (auto error = link(cursor.cluster, cursor.cluster))
                return error;
            cursor.within = 0;
        }
        if (cursor.slots == directory_slots)
            return -TU_EOVERFLOW;
        ++cursor.slots;
        const auto physical = address(cursor.cluster) + cursor.within;
        const auto block = physical & ~uint64_t(511);
        if (block != cursor.buffered) {
            if (auto error = bytes(block, cursor.bytes, 512))
                return error;
            cursor.buffered = block;
        }
        const auto* raw = cursor.bytes + (physical & 511);
        cursor.within += 32;
        cursor.cookie += 1;
        if (!raw[0]) {
            cursor.ended = true;
            return cursor.units ? -TU_EIO : 0;
        }
        if (raw[0] == 0xe5) {
            cursor.expected = cursor.units = 0;
            continue;
        }
        if (raw[11] == 0x0f) {
            const unsigned ordinal = raw[0] & 31;
            if (!ordinal || ordinal > 20 || (raw[0] & 0xa0) || raw[12] || u16(raw + 26))
                return -TU_EIO;
            if (raw[0] & 0x40) {
                if (cursor.units)
                    return -TU_EIO;
                cursor.expected = ordinal;
                cursor.units = ordinal * 13;
                cursor.checksum = raw[13];
            }
            if (ordinal != cursor.expected || raw[13] != cursor.checksum)
                return -TU_EIO;
            constexpr unsigned positions[] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
            for (unsigned i = 0; i < 13; ++i)
                cursor.long_name[(ordinal - 1) * 13 + i] = u16(raw + positions[i]);
            --cursor.expected;
            continue;
        }
        if (raw[11] & 0xc0 || (raw[11] & 0x18) == 0x18)
            return -TU_EIO;
        if (raw[11] & 8) {
            if (cursor.units)
                return -TU_EIO;
            continue;
        }
        // The VFS supplies dot entries from pinned ancestry, never disk pointers.
        if (raw[0] == '.' && (raw[1] == ' ' || (raw[1] == '.' && raw[2] == ' '))) {
            if (cursor.units || !(raw[11] & 0x10))
                return -TU_EIO;
            continue;
        }
        Entry file;
        file.identity = physical + 2;
        file.short_slot = uint32_t(cursor.cookie - 1);
        file.name_slots = cursor.units ? cursor.units / 13 + 1 : 1;
        file.attributes = raw[11];
        file.cluster = uint32_t(u16(raw + 20)) << 16 | u16(raw + 26);
        file.size = u32(raw + 28);
        if (file.cluster & 0xf0000000)
            return -TU_EIO;
        if (auto error = short_name(raw, file.alias))
            return error;
        if (cursor.units) {
            if (cursor.expected || checksum(raw) != cursor.checksum)
                return -TU_EIO;
            if (auto error = long_name(cursor, file.name))
                return error;
        } else {
            for (unsigned i = 0; (file.name[i] = file.alias[i]); ++i) {
            }
        }
        cursor.units = cursor.expected = 0;
        output = file;
        return 1;
    }
    return 0;
}

bool Volume::equal_name(const char* a, const char* b) {
    for (;;) {
        unsigned x = uint8_t(*a++), y = uint8_t(*b++);
        if (x >= 'A' && x <= 'Z')
            x += 32;
        if (y >= 'A' && y <= 'Z')
            y += 32;
        if (x != y)
            return false;
        if (!x)
            return true;
    }
}

long Volume::lookup(const Entry& directory, const char* name, Entry& output) const {
    Cursor cursor;
    if (auto error = begin(directory, cursor))
        return error;
    Entry entry, found;
    bool matched = false;
    for (;;) {
        const auto result = next(cursor, entry);
        if (result < 0)
            return result;
        if (!result)
            break;
        if (!equal_name(name, entry.name) && !equal_name(name, entry.alias))
            continue;
        if (matched)
            return -TU_EIO; // Ambiguous aliases must never choose by disk order.
        found = entry;
        matched = true;
    }
    if (!matched)
        return -TU_ENOENT;
    uint32_t count;
    if (auto error = validate(found, count))
        return error;
    found.directory_cluster = directory.cluster;
    output = found;
    return 0;
}
}

namespace kernel::fat32 {
long Volume::free_clusters(uint32_t& output) const {
    uint8_t data[512];
    uint32_t free = 0, at = 2;
    while (at < clusters_ + 2) {
        const unsigned count = clusters_ + 2 - at < 128 ? clusters_ + 2 - at : 128;
        if (auto error =
                bytes(fat_ + uint64_t(active_) * fat_bytes_ + uint64_t(at) * 4, data, count * 4))
            return error;
        for (unsigned i = 0; i < count; ++i) {
            const auto* p = data + i * 4;
            const uint32_t value = (uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 |
                                    uint32_t(p[3]) << 24) &
                                   0x0fffffff;
            free += value == 0;
        }
        at += count;
    }
    output = free;
    return 0;
}
}

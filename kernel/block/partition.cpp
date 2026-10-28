#include <kernel/partition.hpp>

namespace kernel::partition {
namespace {
uint32_t u32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

uint64_t u64(const uint8_t* p) {
    return u32(p) | uint64_t(u32(p + 4)) << 32;
}

bool equal(const uint8_t* a, const uint8_t* b, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

bool zero(const uint8_t* p, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i)
        if (p[i])
            return false;
    return true;
}

void copy(uint8_t* out, const uint8_t* in, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i)
        out[i] = in[i];
}

uint32_t crc(uint32_t state, const uint8_t* data, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i) {
        state ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            state = (state >> 1) ^ (0xedb88320u & (0u - (state & 1)));
    }
    return state;
}

bool geometry(const Reader& reader) {
    return reader.read && reader.sectors &&
           (reader.sector_bytes == 512 || reader.sector_bytes == 4096) &&
           reader.sectors <= UINT64_MAX / reader.sector_bytes;
}

bool read(const Reader& reader, uint64_t lba, uint8_t* output) {
    return lba < reader.sectors &&
           reader.read(reader.context, lba * reader.sector_bytes, output, reader.sector_bytes);
}

Error append(Catalog& catalog, const Entry& entry) {
    if (catalog.count == capacity)
        return Error::unsupported;
    for (unsigned i = 0; i < catalog.count; ++i) {
        const auto& old = catalog.entries[i];
        // Extents have already been checked against disk/usable limits.
        if (entry.first < old.first + old.sectors && old.first < entry.first + entry.sectors)
            return Error::corrupt;
        if (catalog.format == Format::gpt && equal(entry.unique_guid, old.unique_guid, 16))
            return Error::corrupt;
    }
    catalog.entries[catalog.count++] = entry;
    return Error::none;
}

struct Header {
    uint64_t first, last, table;
    uint32_t count, checksum;
    uint8_t guid[16];
};

Error header(const Reader& reader, uint8_t* bytes, uint64_t self, uint64_t other, Header& out) {
    if (!read(reader, self, bytes))
        return Error::io;
    const uint8_t signature[] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
    if (!equal(bytes, signature, 8))
        return Error::corrupt;
    // Deliberately bounded GPT 1.0 profile, not a guess at future extensions.
    if (u32(bytes + 8) != 0x10000 || u32(bytes + 12) != 92)
        return Error::unsupported;
    const auto expected = u32(bytes + 16);
    for (unsigned i = 16; i < 20; ++i)
        bytes[i] = 0;
    if (~crc(UINT32_MAX, bytes, 92) != expected || u32(bytes + 20) ||
        !zero(bytes + 92, reader.sector_bytes - 92) || u64(bytes + 24) != self ||
        u64(bytes + 32) != other || zero(bytes + 56, 16))
        return Error::corrupt;
    out = {u64(bytes + 40), u64(bytes + 48), u64(bytes + 72), u32(bytes + 80), u32(bytes + 88), {}};
    copy(out.guid, bytes + 56, 16);
    if (!out.count || out.count > capacity || u32(bytes + 84) != 128)
        return Error::unsupported;
    // Reserve at least 16 KiB even when a producer advertises fewer entries.
    const uint64_t blocks = 16384 / reader.sector_bytes;
    if (out.first > out.last || out.first < 2 + blocks || out.last >= reader.sectors - 1 ||
        out.table < 2 || out.table >= reader.sectors - 1 || blocks > reader.sectors - 1 - out.table)
        return Error::corrupt;
    if (self == 1 ? out.table + blocks > out.first : out.table <= out.last)
        return Error::corrupt;
    return Error::none;
}

Error gpt(const Reader& reader, Workspace& work) {
    Header primary{}, backup{};
    auto error = header(reader, work.primary, 1, reader.sectors - 1, primary);
    if (error != Error::none)
        return error;
    error = header(reader, work.backup, reader.sectors - 1, 1, backup);
    if (error != Error::none)
        return error;
    if (primary.first != backup.first || primary.last != backup.last ||
        primary.count != backup.count || primary.checksum != backup.checksum ||
        !equal(primary.guid, backup.guid, 16))
        return Error::corrupt;
    auto& catalog = work.candidate;
    catalog.format = Format::gpt;
    copy(catalog.disk_guid, primary.guid, 16);
    uint32_t checksum = UINT32_MAX;
    const auto per_sector = reader.sector_bytes / 128;
    for (unsigned i = 0; i < primary.count; ++i) {
        if (!(i % per_sector)) {
            if (!read(reader, primary.table + i / per_sector, work.primary) ||
                !read(reader, backup.table + i / per_sector, work.backup))
                return Error::io;
        }
        const auto* entry = work.primary + (i % per_sector) * 128;
        const auto* mirror = work.backup + (i % per_sector) * 128;
        if (!equal(entry, mirror, 128))
            return Error::corrupt;
        checksum = crc(checksum, entry, 128);
        if (zero(entry, 16)) {
            if (!zero(entry, 128))
                return Error::corrupt;
            continue;
        }
        const auto first = u64(entry + 32), last = u64(entry + 40);
        if (first < primary.first || last > primary.last || last < first || zero(entry + 16, 16))
            return Error::corrupt;
        Entry parsed{first, last - first + 1, u64(entry + 48), i + 1, 0, {}, {}};
        copy(parsed.type_guid, entry, 16);
        copy(parsed.unique_guid, entry + 16, 16);
        error = append(catalog, parsed);
        if (error != Error::none)
            return error;
    }
    return ~checksum == primary.checksum ? Error::none : Error::corrupt;
}
}

Error discover(const Reader& reader, Workspace& work, Catalog& output) {
    if (!geometry(reader) || &output == &work.candidate)
        return Error::invalid;
    work.candidate = {};
    if (!read(reader, 0, work.primary))
        return Error::io;
    if (work.primary[510] != 0x55 || work.primary[511] != 0xaa)
        return Error::absent; // Never infer a whole-disk filesystem automatically.
    unsigned protective = 0, occupied = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const auto* p = work.primary + 446 + i * 16;
        if (zero(p, 16))
            continue;
        ++occupied;
        if (p[4] == 0xee)
            ++protective;
    }
    Error error = Error::none;
    if (protective) {
        if (protective != 1 || occupied != 1)
            return Error::unsupported; // Hybrid tables confer ambiguous ownership.
        for (unsigned i = 0; i < 4; ++i) {
            const auto* p = work.primary + 446 + i * 16;
            if (p[4] == 0xee && (u32(p + 8) != 1 || u32(p + 12) != (reader.sectors - 1 > UINT32_MAX
                                                                        ? UINT32_MAX
                                                                        : reader.sectors - 1)))
                return Error::corrupt;
        }
        error = gpt(reader, work);
    } else {
        work.candidate.format = Format::mbr;
        for (unsigned i = 0; i < 4; ++i) {
            const auto* p = work.primary + 446 + i * 16;
            if (zero(p, 16))
                continue;
            if (p[4] == 0x05 || p[4] == 0x0f || p[4] == 0x85)
                return Error::unsupported; // Extended chains require a separate bounded walker.
            const uint64_t first = u32(p + 8), count = u32(p + 12);
            if (!p[4] || (p[0] != 0 && p[0] != 0x80) || !first || !count ||
                first >= reader.sectors || count > reader.sectors - first)
                return Error::corrupt;
            error = append(work.candidate, {first, count, 0, i + 1, p[4], {}, {}});
            if (error != Error::none)
                return error;
        }
    }
    if (error == Error::none)
        output = work.candidate;
    return error;
}

Error extent(const Reader& reader, const Entry& entry, Extent& output) {
    if (!geometry(reader))
        return Error::invalid;
    if (!entry.sectors || entry.first >= reader.sectors ||
        entry.sectors > reader.sectors - entry.first)
        return Error::range;
    output = {entry.first * reader.sector_bytes, entry.sectors * reader.sector_bytes};
    return Error::none;
}

bool translate(const Extent& view, uint64_t offset, size_t bytes, uint64_t& absolute) {
    if (view.bytes > UINT64_MAX - view.offset || offset > view.bytes || bytes > view.bytes - offset)
        return false;
    absolute = view.offset + offset;
    return true;
}
}

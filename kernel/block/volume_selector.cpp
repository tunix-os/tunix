#include <kernel/volume_selector.hpp>
#include <kernel/storage_control.hpp>
#include <kernel/partition_media.hpp>
#include <tunix/abi.h>

namespace kernel::storage {
namespace {
bool prefix(const char* a, const char* b, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

void decimal(char*& out, unsigned value) {
    char digits[10];
    unsigned count = 0;
    do {
        digits[count++] = char('0' + value % 10);
        value /= 10;
    } while (value);
    while (count)
        *out++ = digits[--count];
}

}

void volume_name(char* out, unsigned disk, unsigned part) {
    __builtin_memcpy(out, "disk", 4);
    out += 4;
    decimal(out, disk);
    *out++ = 'p';
    decimal(out, part);
    *out = 0;
}

namespace {
unsigned hex(char c) {
    return c >= '0' && c <= '9'   ? unsigned(c - '0')
           : c >= 'a' && c <= 'f' ? unsigned(c - 'a' + 10)
           : c >= 'A' && c <= 'F' ? unsigned(c - 'A' + 10)
                                  : 16;
}

void uuid(const uint8_t* bytes, bool gpt, char* out) {
    static constexpr unsigned order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    constexpr char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            *out++ = '-';
        const auto b = bytes[gpt ? order[i] : i];
        *out++ = digits[b >> 4];
        *out++ = digits[b & 15];
    }
    *out = 0;
}

bool identifier(const char* requested, const char* actual) {
    while (*requested && *actual) {
        if (*requested == '-' && *actual == '-') {
            ++requested;
            ++actual;
            continue;
        }
        const unsigned digit = hex(*requested++);
        if (digit >= 16 || digit != hex(*actual++))
            return false;
    }
    return !*requested && !*actual;
}

struct Search {
    const char* source;
    const block::Device* device;
    unsigned disk;
    Volume found;
    bool ambiguous = false;
    unsigned partition = 0;
    const char* fs_uuid = nullptr;
};

long probe(void* context, const partition::Reader& reader, const partition::Catalog& catalog) {
    auto& search = *static_cast<Search*>(context);
    for (unsigned i = 0; i < catalog.count; ++i) {
        const auto& entry = catalog.entries[i];
        if (search.partition && entry.number != search.partition)
            continue;
        partition::Extent range;
        if (partition::extent(reader, entry, range) != partition::Error::none)
            return -TU_EIO;
        char name[128];
        volume_name(name, search.disk, entry.number);
        bool match = !search.fs_uuid && equal(name, search.source);
        if (!search.fs_uuid && prefix(search.source, "PARTUUID=", 9)) {
            if (catalog.format == partition::Format::gpt) {
                uuid(entry.unique_guid, true, name);
            } else {
                uint8_t signature[4];
                if (!reader.read(reader.context, 440, signature, sizeof(signature)))
                    return -TU_EIO;
                constexpr char digits[] = "0123456789abcdef";
                unsigned n = 0;
                for (unsigned j = 4; j; --j) {
                    name[n++] = digits[signature[j - 1] >> 4];
                    name[n++] = digits[signature[j - 1] & 15];
                }
                name[n++] = '-';
                name[n++] = digits[(entry.number >> 4) & 15];
                name[n++] = digits[entry.number & 15];
                name[n] = 0;
            }
            match = identifier(search.source + 9, name);
        } else if (search.fs_uuid || prefix(search.source, "LABEL=", 6)) {
            uint8_t super[136], boot[90];
            if (range.bytes < 1160)
                continue;
            if (!reader.read(reader.context, range.offset + 1024, super, sizeof(super)) ||
                !reader.read(reader.context, range.offset, boot, sizeof(boot)))
                return -TU_EIO;
            const bool ext = super[56] == 0x53 && super[57] == 0xef;
            const bool fat = boot[82] == 'F' && boot[83] == 'A' && boot[84] == 'T' &&
                             boot[85] == '3' && boot[86] == '2';
            if (ext || fat) {
                if (search.fs_uuid) {
                    if (ext)
                        uuid(super + 104, false, name);
                    else {
                        constexpr char digits[] = "0123456789abcdef";
                        unsigned n = 0;
                        for (unsigned j = 4; j; --j) {
                            if (j == 2)
                                name[n++] = '-';
                            const auto b = boot[67 + j - 1];
                            name[n++] = digits[b >> 4];
                            name[n++] = digits[b & 15];
                        }
                        name[n] = 0;
                    }
                    match = identifier(search.fs_uuid, name);
                } else {
                    const unsigned length = ext ? 16 : 11;
                    __builtin_memcpy(name, ext ? super + 120 : boot + 71, length);
                    name[length] = 0;
                    if (fat) {
                        unsigned n = length;
                        while (n && name[n - 1] == ' ')
                            name[--n] = 0;
                    }
                    match = equal(search.source + 6, name);
                }
            }
        }
        if (match) {
            if (search.found.device)
                search.ambiguous = true;
            search.found = {
                search.device, entry.number,  storage::revision(*search.device),       search.disk,
                entry.first,   entry.sectors, catalog.format == partition::Format::gpt};
        }
    }
    return 0;
}

}

long resolve_volume(const char* source, Volume& result, const Volume* scope) {
    if (!*source)
        return -TU_EINVAL;
    const bool native = prefix(source, "tunix:", 6);
    if (native)
        source += 6;
    const bool named = prefix(source, "disk", 4);
    Search search{source, nullptr, 0, {}, false};
    if (native && !named)
        search.fs_uuid = source;
    else if (prefix(source, "UUID=", 5))
        search.fs_uuid = source + 5;
    for (unsigned disk = 0; disk < block::device_count(); ++disk) {
        if (scope && scope->device && scope->device != block::device(disk))
            continue;
        search.partition = scope && scope->device ? scope->partition : 0;
        if (named) {
            const char* p = source + 4;
            unsigned number = 0;
            if (*p < '0' || *p > '9')
                return -TU_EINVAL;
            while (*p >= '0' && *p <= '9') {
                const unsigned digit = unsigned(*p++ - '0');
                if (number > (~0u - digit) / 10)
                    return -TU_EINVAL;
                number = number * 10 + digit;
            }
            if (*p++ != 'p' || *p < '0' || *p > '9')
                return -TU_EINVAL;
            if (number != disk)
                continue;
        }
        search.device = block::device(disk);
        if (!block::online(*search.device))
            continue;
        search.disk = disk;
        auto next = search;
        const auto error = partition::inspect(*search.device, probe, &next);
        if (!block::online(*search.device))
            continue;
        if (error && error != -TU_EINVAL && error != -TU_ENOTSUP)
            return error;
        if (!error)
            search = next;
    }
    if (search.ambiguous)
        return -TU_EEXIST;
    if (!search.found.device)
        return scope && scope->device ? -TU_EPERM : -TU_ENOENT;
    result = search.found;
    return 0;
}

}

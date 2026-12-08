#pragma once
#include <stdint.h>
#include <stddef.h>
#include <tunix/tls_layout.hpp>

namespace tunix::loader {
// Checked mapped-object metadata shared by startup and runtime loading. Parsing
// publishes neither object fields nor TLS layout changes on failure.
struct Elf {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct Phdr {
    uint32_t type, flags;
    uint64_t offset, address, physical, file_bytes, memory_bytes, alignment;
};

/** Linux's executable loader bounds program-header storage to 64 KiB. */
constexpr size_t program_header_bytes_limit = 65536;

constexpr bool valid_program_header_count(unsigned count) {
    return count && count <= program_header_bytes_limit / sizeof(Phdr);
}

constexpr bool valid_load_alignment(uint64_t address, uint64_t offset, uint64_t alignment) {
    return alignment <= 1 || (!(alignment & (alignment - 1)) &&
                              !((address ^ offset) & (alignment - 1)));
}

struct Dynamic {
    int64_t tag;
    uint64_t value;
};

struct Symbol {
    uint32_t name;
    uint8_t info, other;
    uint16_t section;
    uint64_t value, size;
};

struct Rela {
    uint64_t offset, info;
    int64_t addend;
};

static_assert(sizeof(Elf) == 64 && sizeof(Phdr) == 56 && sizeof(Symbol) == 24 &&
              sizeof(Dynamic) == 16 && sizeof(Rela) == 24);

/** Require the dynamic entries to be backed by the same file bytes in a
 * readable load segment. Zero-fill must not supply a missing DT_NULL. */
template <class Header>
inline bool valid_dynamic_table(const Header* headers, unsigned count,
                                const Header& table) {
    if (!table.file_bytes || table.file_bytes > table.memory_bytes ||
        table.file_bytes % sizeof(Dynamic) || table.address % alignof(Dynamic))
        return false;
    for (unsigned i = 0; i < count; ++i) {
        const auto& load = headers[i];
        if (load.type != 1 || !(load.flags & 4) ||
            table.address < load.address || table.offset < load.offset)
            continue;
        const auto delta = table.address - load.address;
        if (delta == table.offset - load.offset && delta <= load.file_bytes &&
            table.file_bytes <= load.file_bytes - delta)
            return true;
    }
    return false;
}

/** Visit only load-owned pages in an ELF RELRO range. Linker alignment can
 * put holes between those pages. Check the complete record before callbacks. */
template <class Header, class Visit>
inline bool visit_relro(const Header* headers, unsigned count, const Header& relro,
                        uintptr_t base, Visit visit) {
    if (!relro.memory_bytes)
        return true;
    if (relro.address > UINTPTR_MAX - base ||
        relro.memory_bytes > UINTPTR_MAX - base - relro.address)
        return false;
    const auto first = relro.address;
    const auto last = first + relro.memory_bytes - 1;
    const auto begin = first & ~uintptr_t(4095);
    const auto end = (last + 1) & ~uintptr_t(4095);
    bool first_owned = false, last_owned = false;
    for (unsigned i = 0; i < count; ++i) {
        const auto& load = headers[i];
        if (load.type != 1 || !load.memory_bytes)
            continue;
        if (load.address > UINTPTR_MAX - 4095 ||
            load.memory_bytes > UINTPTR_MAX - 4095 - load.address)
            return false;
        const auto load_begin = load.address & ~uintptr_t(4095);
        const auto load_end = (load.address + load.memory_bytes + 4095) & ~uintptr_t(4095);
        if (load_end <= begin || load_begin > last)
            continue;
        if ((load.flags & 5) != 4)
            return false;
        first_owned |= first >= load.address && first < load_end;
        last_owned |= last >= load.address && last < load_end;
    }
    if (!first_owned || !last_owned)
        return false;
    for (unsigned i = 0; i < count; ++i) {
        const auto& load = headers[i];
        if (load.type != 1 || !load.memory_bytes)
            continue;
        const auto load_begin = load.address & ~uintptr_t(4095);
        const auto load_end = (load.address + load.memory_bytes + 4095) & ~uintptr_t(4095);
        const auto from = begin > load_begin ? begin : load_begin;
        const auto to = end < load_end ? end : load_end;
        if (from < to && !visit(base + from, to - from))
            return false;
    }
    return true;
}

struct Object {
    uintptr_t base = 0;
    size_t mapped_bytes = 0;
    const Phdr* phdr = nullptr;
    unsigned count = 0;
    const Dynamic* dynamic = nullptr;
    size_t dynamic_count = 0;
    const Symbol* symbols = nullptr;
    size_t symbol_count = 0;
    const char* strings = nullptr;
    size_t string_bytes = 0;
    const Rela* rela = nullptr;
    size_t rela_bytes = 0;
    const Rela* plt = nullptr;
    size_t plt_bytes = 0;
    const Phdr* tls = nullptr;
    size_t tls_offset = 0;
    char name[96]{};
    unsigned initialization = 0;
    // Uses the v1 handoff's trailing padding. Old dependencies always have a
    // nonempty inline name, so their padding never selects the external form.
    uint32_t extended_name_bytes = 0;
};

inline const char* dependency_name(const Object& object) {
    if (!object.name[0] && object.extended_name_bytes && object.phdr)
        return reinterpret_cast<const char*>(object.phdr + object.count);
    return object.name;
}

inline size_t header_bytes(unsigned count, size_t extended_name_bytes) {
    return (count * sizeof(Phdr) + extended_name_bytes + 4095) & ~size_t(4095);
}

static_assert(offsetof(Object, initialization) + 8 == sizeof(Object));

inline bool range(const Object& object, uintptr_t address, size_t bytes, unsigned flags = 4) {
    if (address < object.base || bytes > UINTPTR_MAX - address)
        return false;
    const auto relative = address - object.base;
    for (unsigned i = 0; i < object.count; ++i) {
        const auto& p = object.phdr[i];
        if (p.type == 1 && (p.flags & flags) == flags && relative >= p.address &&
            relative - p.address <= p.memory_bytes &&
            bytes <= p.memory_bytes - (relative - p.address))
            return true;
    }
    return false;
}

#define VERIFY(condition, message)                                                                 \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            error = message;                                                                       \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

enum class LoadPhase { startup, runtime };

inline bool inspect(Object& output, size_t& extent, const char*& error,
                    LoadPhase phase = LoadPhase::runtime) {
    Object object = output;
    size_t tls_bytes = extent;
    error = nullptr;
    VERIFY(object.phdr && valid_program_header_count(object.count), "program header count");
    for (unsigned i = 0; i < object.count; ++i) {
        const auto& p = object.phdr[i];
        if (p.type == 2) {
            VERIFY(!object.dynamic && p.address <= UINTPTR_MAX - object.base &&
                       valid_dynamic_table(object.phdr, object.count, p) &&
                       range(object, object.base + p.address, p.file_bytes),
                   "dynamic range");
            object.dynamic = reinterpret_cast<const Dynamic*>((object.base + p.address));
            object.dynamic_count = p.file_bytes / sizeof(Dynamic);
        }
        if (p.type == 7) {
            VERIFY(!object.tls && p.address <= UINTPTR_MAX - object.base &&
                       p.file_bytes <= p.memory_bytes &&
                       (!p.alignment ||
                        (!(p.alignment & (p.alignment - 1)) && !(p.address % p.alignment))) &&
                       range(object, (object.base + p.address), p.file_bytes),
                   "TLS range");
            object.tls = &p;
            const size_t alignment = p.alignment ? p.alignment : 1;
            VERIFY(p.memory_bytes <= SIZE_MAX - tls_bytes &&
                       tls::aligned_size(tls_bytes + p.memory_bytes, alignment, tls_bytes),
                   "TLS extent");
            object.tls_offset = tls_bytes;
        }
    }
    VERIFY(object.dynamic, "missing dynamic table");
    uintptr_t hash = 0;
    bool terminated = false;
    for (size_t i = 0; i < object.dynamic_count; ++i) {
        const auto d = object.dynamic[i];
        if (!d.tag) {
            terminated = true;
            break;
        }
        switch (d.tag) {
        case 4:
            hash = (object.base + d.value);
            break;
        case 5:
            object.strings = reinterpret_cast<const char*>((object.base + d.value));
            break;
        case 6:
            object.symbols = reinterpret_cast<const Symbol*>((object.base + d.value));
            break;
        case 10:
            object.string_bytes = d.value;
            break;
        case 11:
            VERIFY(d.value == sizeof(Symbol), "symbol stride");
            break;
        case 7:
            object.rela = reinterpret_cast<const Rela*>((object.base + d.value));
            break;
        case 8:
            object.rela_bytes = d.value;
            break;
        case 9:
            VERIFY(d.value == sizeof(Rela), "relocation stride");
            break;
        case 23:
            object.plt = reinterpret_cast<const Rela*>((object.base + d.value));
            break;
        case 2:
            object.plt_bytes = d.value;
            break;
        case 20:
            VERIFY(d.value == 7, "PLT relocation format");
            break;
        case 30:
            VERIFY(!(d.value & ~uint64_t(8 | 16)), "unsupported dynamic flags");
            break;
        case 0x6ffffffb: { // DT_FLAGS_1: NOW, PIE and startup NODELETE.
            // Startup objects already remain mapped until exit. Runtime
            // inspection still rejects a permanent module-retention request.
            const uint64_t allowed = 1 | 0x08000000 | (phase == LoadPhase::startup ? 8 : 0);
            VERIFY(!(d.value & ~allowed), "unsupported loader flags");
            break;
        }
        case 15: // RPATH/RUNPATH and symbolic binding are outside the fixed /lib policy.
        case 16:
        case 29:
        case 32: // Preinit arrays require a separate startup phase.
        case 33:
        case 17:
        case 22:
        case 35:
        case 36:
        case 0x6ffffff0:
        case 0x6ffffffe:
        case 0x6ffffffc:
            return error = "unsupported relocation/version format", false;
        default:
            break;
        }
    }
    VERIFY(terminated && object.symbols && object.strings && hash && !(hash % alignof(uint32_t)) &&
               range(object, hash, 8),
           "dynamic metadata");
    object.symbol_count = reinterpret_cast<const uint32_t*>(hash)[1];
    VERIFY(!(uintptr_t(object.symbols) % alignof(Symbol)) &&
               !(uintptr_t(object.rela) % alignof(Rela)) &&
               !(uintptr_t(object.plt) % alignof(Rela)) &&
               range(object, uintptr_t(object.symbols), object.symbol_count * sizeof(Symbol)) &&
               range(object, uintptr_t(object.strings), object.string_bytes) &&
               !(object.rela_bytes % sizeof(Rela)) && !(object.plt_bytes % sizeof(Rela)) &&
               (!object.rela_bytes || range(object, uintptr_t(object.rela), object.rela_bytes)) &&
               (!object.plt_bytes || range(object, uintptr_t(object.plt), object.plt_bytes)),
           "dynamic table bounds");
    output = object;
    extent = tls_bytes;
    return true;
}

#undef VERIFY
}

#pragma once
#include <tunix/loader_object.hpp>

namespace tunix::loader {
struct Definition {
    uintptr_t value = 0;
    uint64_t tls_id = 0;
    size_t tls_value = 0, tls_offset = 0;
    bool tls = false, static_tls = false;
};

// Resolution supplies scope/lifetime policy. This routine only applies checked
// eager native RELA relocations to a private staging image, before W^X/RELRO.
template <class Resolve>
bool relocate(Object& object, const Rela* entries, size_t bytes, uint64_t tls_id, bool static_tls,
              Resolve resolve, const char*& error) {
    error = nullptr;
    if (bytes % sizeof(Rela) || (bytes && !entries)) {
        error = "relocation table";
        return false;
    }
    for (size_t i = 0; i < bytes / sizeof(Rela); ++i) {
        const auto& r = entries[i];
        const unsigned type = uint32_t(r.info), index = r.info >> 32;
        if (!type)
            continue;
        const auto target = object.base + r.offset;
        if (!range(object, target, sizeof(uint64_t), 6)) {
            error = "relocation target";
            return false;
        }
        uint64_t value = 0;
        if (type == 8) {
            if (index) {
                error = "relative symbol";
                return false;
            }
            value = object.base + r.addend;
        } else {
            Definition definition;
            if (!index && (type == 16 || type == 17 || type == 18)) {
                if (!object.tls) {
                    error = "local TLS module";
                    return false;
                }
                definition.tls = true;
                definition.static_tls = static_tls;
                definition.tls_id = tls_id;
                definition.tls_offset = object.tls_offset;
            } else if (!resolve(index, definition, error)) {
                return false;
            }
            switch (type) {
            case 1:
                value = definition.value + r.addend;
                break;
            case 6:
            case 7:
                value = definition.value;
                break;
            case 16:
                if (!definition.tls) {
                    error = "TLS module definition";
                    return false;
                }
                value = definition.tls_id;
                break;
            case 17:
                if (!definition.tls) {
                    error = "TLS symbol";
                    return false;
                }
                value = definition.tls_value + r.addend;
                break;
            case 18:
                if (!definition.tls || !definition.static_tls) {
                    error = "initial-exec TLS requires startup allocation";
                    return false;
                }
                value = definition.tls_value - definition.tls_offset + r.addend;
                break;
            default:
                error = "unsupported relocation";
                return false;
            }
        }
        // ELF relocation offsets need not have C++ uint64_t alignment.
        __builtin_memcpy(reinterpret_cast<void*>(target), &value, sizeof(value));
    }
    return true;
}

inline const char* name(const Object& object, size_t offset) {
    if (offset >= object.string_bytes)
        return nullptr;
    for (size_t i = offset; i < object.string_bytes; ++i)
        if (!object.strings[i])
            return object.strings + offset;
    return nullptr;
}

inline bool definition(const Object& object, const Symbol& symbol, uint64_t id, bool startup,
                       Definition& out) {
    const auto kind = symbol.info & 15;
    if (kind == 10 || (symbol.info >> 4) > 2)
        return false; // IFUNC callbacks need a separate policy.
    out = {};
    if (kind == 6) {
        if (!object.tls || symbol.value >= object.tls->memory_bytes ||
            symbol.size > object.tls->memory_bytes - symbol.value)
            return false;
        out.tls = true;
        out.static_tls = startup;
        out.tls_id = id;
        out.tls_value = symbol.value;
        out.tls_offset = object.tls_offset;
    } else {
        out.value = symbol.section == 0xfff1 ? symbol.value : object.base + symbol.value;
        if (symbol.section != 0xfff1 &&
            !range(object, out.value, symbol.size ? symbol.size : 1, kind == 2 ? 5 : 4))
            return false;
    }
    return true;
}
}

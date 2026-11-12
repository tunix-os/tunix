#pragma once
#include <tunix/loader_object.hpp>

namespace tunix::loader {
#define VERIFY(condition, message)                                                                 \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            error = message;                                                                       \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

// GNU ld may extend RELRO through the final page's zero padding beyond
// p_memsz. Only pages owned by a readable PT_LOAD may be protected.
inline bool relro_range(const Object& object, const Phdr& relro) {
    if (!relro.memory_bytes)
        return true;
    if (relro.address > UINTPTR_MAX - object.base ||
        relro.memory_bytes > UINTPTR_MAX - object.base - relro.address)
        return false;
    const auto end = relro.address + relro.memory_bytes;
    for (unsigned i = 0; i < object.count; ++i) {
        const auto& load = object.phdr[i];
        if (load.type != 1 || !(load.flags & 4) || !load.memory_bytes ||
            load.address > UINTPTR_MAX - 4095 ||
            load.memory_bytes > UINTPTR_MAX - 4095 - load.address)
            continue;
        if (relro.address >= load.address &&
            end <= ((load.address + load.memory_bytes + 4095) & ~uintptr_t(4095)))
            return true;
    }
    return false;
}

// Resolver execution needs RX code while relocation destinations remain writable.
// Call seal_relro only after all ordinary and IFUNC relocations are complete.
inline bool protect_segments(Object& object, const char*& error) {
    error = nullptr;
    // Keep the complete reservation while resetting segment permissions. Holes
    // remain PROT_NONE; writable relocation pages become RX/RW below.
    if (object.mapped_bytes)
        VERIFY(!mprotect(reinterpret_cast<void*>(object.base), object.mapped_bytes, PROT_NONE),
               "library hole protection");
    for (unsigned i = 0; i < object.count; ++i) {
        const auto& p = object.phdr[i];
        if (p.type != 1 || !p.memory_bytes)
            continue;
        const auto begin = (object.base + (p.address & ~uintptr_t(4095)));
        const auto end = (object.base + ((p.address + p.memory_bytes + 4095) & ~uintptr_t(4095)));
        VERIFY(!mprotect(reinterpret_cast<void*>(begin), end - begin,
                         PROT_READ | ((p.flags & 2) ? PROT_WRITE : 0) |
                             ((p.flags & 1) ? PROT_EXEC : 0)),
               "segment protection");
    }
    return true;
}

inline bool seal_relro(Object& object, const char*& error) {
    error = nullptr;
    for (unsigned i = 0; i < object.count; ++i) {
        const auto& p = object.phdr[i];
        if (p.type != 0x6474e552)
            continue;
        VERIFY(relro_range(object, p), "RELRO range");
        const auto begin = (object.base + (p.address & ~uintptr_t(4095)));
        const auto end = (object.base + ((p.address + p.memory_bytes) & ~uintptr_t(4095)));
        VERIFY(end >= begin && (!(end - begin) ||
                                !mprotect(reinterpret_cast<void*>(begin), end - begin, PROT_READ)),
               "RELRO protection");
    }
    return true;
}

// Existing callers retain the complete protection transaction until their
// explicit resolver phase is wired between these two operations.
inline bool protect(Object& object, const char*& error) {
    return protect_segments(object, error) && seal_relro(object, error);
}

#undef VERIFY
}

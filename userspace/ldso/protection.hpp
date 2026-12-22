// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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

// GNU ld can include final-page padding and inter-segment alignment holes.
inline bool relro_range(const Object& object, const Phdr& relro) {
    return visit_relro(object.phdr, object.count, relro, object.base,
                       [](uintptr_t, size_t) { return true; });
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
        VERIFY(visit_relro(object.phdr, object.count, p, object.base,
                           [](uintptr_t address, size_t bytes) {
                               return !mprotect(reinterpret_cast<void*>(address), bytes, PROT_READ);
                           }),
               "RELRO range or protection");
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

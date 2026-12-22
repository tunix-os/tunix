// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/loader_object.hpp>

namespace tunix::loader {
/** Checked native ET_DYN load geometry, shared by the kernel and both loaders.
 * Metadata parsing grants no authority: the kernel separately requires an
 * admitted immutable-source descriptor. Segments own disjoint complete pages;
 * holes remain reserved and inaccessible. @see docs/runtime-loader.md
 */
struct ImageLayout {
    // Four-level x86-64 user VA. The kernel additionally requires a free,
    // page-aligned range inside the particular process address space.
    static constexpr size_t maximum = 1ull << 47;
    size_t bytes = 0; ///< Page-rounded extent from load bias, including holes.
    size_t alignment = 4096; ///< Required alignment of the selected load bias.
};

inline bool image_header(const Elf& elf, size_t bytes) {
    return elf.ident[0] == 0x7f && elf.ident[1] == 'E' && elf.ident[2] == 'L' &&
           elf.ident[3] == 'F' && elf.ident[4] == 2 && elf.ident[5] == 1 && elf.ident[6] == 1 &&
           elf.type == 3 && elf.machine == 62 && elf.version == 1 && elf.ehsize == sizeof(Elf) &&
           elf.phentsize == sizeof(Phdr) && valid_program_header_count(elf.phnum) &&
           !(elf.phoff % alignof(Phdr)) && elf.phoff <= bytes &&
           elf.phnum * sizeof(Phdr) <= bytes - elf.phoff;
}

/** Validate before reserving any VA; failure leaves output unchanged. */
inline bool image_layout(const Elf& elf, const Phdr* headers, size_t bytes, ImageLayout& output) {
    if (!image_header(elf, bytes) || !headers)
        return false;
    ImageLayout candidate;
    for (unsigned i = 0; i < elf.phnum; ++i) {
        const auto& p = headers[i];
        if ((p.file_bytes && (p.offset > bytes || p.file_bytes > bytes - p.offset)) ||
            p.file_bytes > p.memory_bytes || p.memory_bytes > UINT64_MAX - p.address)
            return false;
        if (p.type != 1)
            continue;
        if (p.address > ImageLayout::maximum || p.memory_bytes > ImageLayout::maximum - p.address ||
            !(p.flags & 4) || (p.flags & 3) == 3 || (p.address & 4095) != (p.offset & 4095) ||
            !valid_load_alignment(p.address, p.offset, p.alignment))
            return false;
        if (p.alignment > candidate.alignment)
            candidate.alignment = p.alignment;
        if (!p.memory_bytes)
            continue;
        const auto begin = p.address & ~uintptr_t(4095);
        const auto end = (p.address + p.memory_bytes + 4095) & ~uintptr_t(4095);
        for (unsigned j = 0; j < i; ++j) {
            const auto& other = headers[j];
            if (other.type == 1 && other.memory_bytes && end > (other.address & ~uintptr_t(4095)) &&
                begin < ((other.address + other.memory_bytes + 4095) & ~uintptr_t(4095)))
                return false;
        }
        if (end > candidate.bytes)
            candidate.bytes = end;
    }
    if (!candidate.bytes)
        return false;
    output = candidate;
    return true;
}
}

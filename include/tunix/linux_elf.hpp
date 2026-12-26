// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/cpu_features.h>
#include <tunix/loader_object.hpp>

namespace tunix::loader {
/** Linux x86-64 object roles. Placement, CET and descriptor authority are
 * checked separately for each image. A DSO can itself carry PT_INTERP
 * (notably libc.so.6), which has no effect when opened as a library. */
enum class LinuxUse { program, interpreter, library };

/** Test the declared ISA minimum against the common usable CPU set. Even
 * diagnostic builds that disable AVX state must reject a v3 requirement.
 * Future, unknown levels require explicit kernel support. */
inline constexpr bool linux_isa(uint32_t needed, uint64_t features) {
    const uint32_t available =
        3u | (features & TU_CPU_AVX2 ? 4u : 0u) | (features & TU_CPU_X86_64_V4 ? 8u : 0u);
    return !(needed & ~available);
}

inline constexpr char linux_interpreter[] = "/lib64/ld-linux-x86-64.so.2";

/** Check the additional worker contract on a validated x86-64 ELF header
 * and its complete program table. Read takes a byte offset, destination and
 * length and must fail on an out-of-file range. Never resolves PT_INTERP.
 *
 * A static PIE has PT_DYNAMIC for its own relocations. It must advertise
 * DF_1_PIE and run without a second image. The supplied interpreter also
 * has to relocate itself. The kernel never relocates Linux code.
 */
template <class Read>
bool linux_object(const Elf& elf, const Phdr* headers, LinuxUse use, Read read) {
    if ((elf.ident[7] != 0 && elf.ident[7] != 3) || elf.phoff % alignof(Phdr) ||
        (elf.type != 2 && elf.type != 3) || (use != LinuxUse::program && elf.type != 3))
        return false; // System V or GNU/Linux OSABI
    const Phdr* dynamic = nullptr;
    bool stack = false, entry = false, phdr = false, interpreter = false;
    uint64_t previous_end = 0;
    for (unsigned i = 0; i < elf.phnum; ++i) {
        const auto& p = headers[i];
        switch (p.type) {
        case 1: // PT_LOAD, ascending in the x86-64 ABI and glibc loadcmds
            if (p.address < previous_end || p.memory_bytes > UINT64_MAX - p.address)
                return false;
            previous_end = p.address + p.memory_bytes;
            if ((p.flags & 1) && elf.entry >= p.address && elf.entry - p.address < p.file_bytes)
                entry = true;
            if ((p.flags & 4) && elf.phoff >= p.offset && elf.phoff - p.offset <= p.file_bytes &&
                elf.phnum * sizeof(Phdr) <= p.file_bytes - (elf.phoff - p.offset))
                phdr = true;
            break;
        case 2: // PT_DYNAMIC
            if (dynamic || !valid_dynamic_table(headers, elf.phnum, p))
                return false;
            dynamic = &p;
            break;
        case 3: { // PT_INTERP
            char name[sizeof(linux_interpreter)];
            if (use == LinuxUse::interpreter || interpreter || p.file_bytes != sizeof(name) ||
                !read(p.offset, name, sizeof(name)))
                return false;
            for (size_t j = 0; j < sizeof(name); ++j)
                if (name[j] != linux_interpreter[j])
                    return false;
            interpreter = true;
            break;
        }
        case 0x6474e551: // PT_GNU_STACK
            if (stack || (p.flags & 1))
                return false;
            stack = true;
            break;
        }
    }
    if (use != LinuxUse::library && (!entry || !phdr))
        return false;
    if (!dynamic)
        return use == LinuxUse::program && !interpreter && elf.type == 2;
    if (dynamic->file_bytes > UINT64_MAX - dynamic->offset)
        return false;
    bool pie = false, flags_seen = false, needs_library = false;
    for (uint64_t offset = 0; offset < dynamic->file_bytes; offset += sizeof(Dynamic)) {
        Dynamic item;
        if (!read(dynamic->offset + offset, &item, sizeof(item)))
            return false;
        switch (item.tag) {
        case 0: // DT_NULL
            if (use == LinuxUse::library)
                return !pie;
            if (use == LinuxUse::interpreter)
                return !needs_library && !pie;
            return interpreter || (elf.type == 3 && pie && !needs_library);
        case 1: // DT_NEEDED
            needs_library = true;
            break;
        case 22:         // DT_TEXTREL
        case 0x6ffffefb: // DT_DEPAUDIT
        case 0x6ffffefc: // DT_AUDIT
        case 0x7ffffffd: // DT_AUXILIARY
        case 0x7fffffff: // DT_FILTER
            return false;
        case 30:                // DT_FLAGS
            if (item.value & 4) // DF_TEXTREL
                return false;
            break;
        case 0x6ffffffb: // DT_FLAGS_1
            if (flags_seen)
                return false;
            flags_seen = true;
            pie = item.value & 0x08000000; // DF_1_PIE
            break;
        }
    }
    return false; // No terminator in the file-backed table.
}
}

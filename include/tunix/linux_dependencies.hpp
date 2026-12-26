// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/linux_elf.hpp>
#include <stdlib.h>
#include <string.h>

namespace tunix::loader {
/** Walk the Linux loader's dependency and GNU symbol version records.
 *
 * Host qualification and tpkg use this on a validated program table in
 * process context. No dependency on optional ELF section headers or an
 * installed Linux linker. Read is a bounded file-offset read. Visit receives
 * (direction, SONAME, version) in file order. Empty version means a library
 * name alone. Strings borrow the current file's string table. A malformed
 * record, failed allocation or rejected callback fails the whole check. */
template <class Read, class Visit>
bool linux_dependencies(const Elf& elf, const Phdr* headers, Read read, Visit visit) {
    // Elf64_Verdef/Verdaux and Elf64_Verneed/Vernaux. Offsets are relative
    // to the containing record, not file offsets or absolute addresses.
    struct Definition {
        uint16_t version, flags, index, count;
        uint32_t hash, aux, next;
    };

    struct Parent {
        uint32_t name, next;
    };

    struct Need {
        uint16_t version, count;
        uint32_t library, aux, next;
    };

    struct Auxiliary {
        uint32_t hash;
        uint16_t flags, other;
        uint32_t name, next;
    };

    static_assert(sizeof(Definition) == 20 && sizeof(Parent) == 8 && sizeof(Need) == 16 &&
                  sizeof(Auxiliary) == 16);
    const Phdr* dynamic = nullptr;
    for (unsigned i = 0; i < elf.phnum; ++i) {
        if (headers[i].type == 2)
            dynamic = headers + i;
    }
    if (!dynamic)
        return true;
    if (!valid_dynamic_table(headers, elf.phnum, *dynamic))
        return false;

    auto file_bytes = [&](uint64_t address, void* destination, size_t size) {
        for (unsigned i = 0; i < elf.phnum; ++i) {
            const auto& load = headers[i];
            if (load.type != 1 || !(load.flags & 4) || load.address > address)
                continue;
            const uint64_t delta = address - load.address;
            if (delta <= load.file_bytes && size <= load.file_bytes - delta)
                return !destination || read(load.offset + delta, destination, size);
        }
        return false;
    };
    auto each_tag = [&](auto handle) {
        for (uint64_t delta = 0; delta < dynamic->file_bytes; delta += sizeof(Dynamic)) {
            Dynamic item;
            if (!read(dynamic->offset + delta, &item, sizeof(item)))
                return false;
            if (!item.tag)
                return true;
            if (!handle(item.tag, item.value))
                return false;
        }
        return false;
    };

    struct Tag {
        uint64_t value = 0;
        bool present = false;

        bool set(uint64_t v) {
            if (present)
                return false;
            value = v;
            present = true;
            return true;
        }
    } strings, bytes, soname, verdef, verdefs, verneed, verneeds;

    bool needs = false;
    if (!each_tag([&](int64_t tag, uint64_t value) {
            switch (tag) {
            case 1:
                needs = true;
                break;
            case 5:
                return strings.set(value);
            case 10:
                return bytes.set(value);
            case 14:
                return soname.set(value);
            case 0x6ffffffc:
                return verdef.set(value);
            case 0x6ffffffd:
                return verdefs.set(value);
            case 0x6ffffffe:
                return verneed.set(value);
            case 0x6fffffff:
                return verneeds.set(value);
            }
            return true;
        }) ||
        verdef.present != verdefs.present || verneed.present != verneeds.present)
        return false;
    if (!needs && !soname.present && !verdef.present && !verneed.present)
        return true;
    if (!strings.present || !bytes.value || !file_bytes(strings.value, nullptr, bytes.value) ||
        (verdef.present && !verdefs.value) || (verneed.present && !verneeds.value))
        return false;

    struct Table {
        char* data;

        ~Table() {
            free(data);
        }
    } table{static_cast<char*>(malloc(bytes.value))};

    // The final NUL bounds all name walks, including string suffix aliases.
    if (!table.data || !file_bytes(strings.value, table.data, bytes.value) ||
        table.data[bytes.value - 1])
        return false;
    auto name = [&](uint64_t offset) -> const char* {
        if (offset >= bytes.value || !table.data[offset])
            return nullptr;
        const char* value = table.data + offset;
        for (auto p = value; *p; ++p)
            if (*p < ' ' || *p > '~' || *p == '/')
                return nullptr;
        return strcmp(value, ".") && strcmp(value, "..") ? value : nullptr;
    };
    auto library = soname.present ? name(soname.value) : nullptr;
    if (soname.present && (!library || !visit("provide", library, "")))
        return false;
    if (needs && !each_tag([&](int64_t tag, uint64_t value) {
            return tag != 1 || (name(value) && visit("need", name(value), ""));
        }))
        return false;

    // Require strictly forward, non-wrapping chains with exactly the declared
    // number of records. Only the first Verdaux names the exported version.
    auto advance = [](uint64_t& cursor, uint32_t offset, size_t minimum) {
        if (offset < minimum || offset > UINT64_MAX - cursor)
            return false;
        cursor += offset;
        return true;
    };
    uint64_t at = verdef.value;
    for (uint64_t i = 0; i < verdefs.value; ++i) {
        Definition record;
        uint64_t aux = at;
        if (!file_bytes(at, &record, sizeof(record)) || record.version != 1 || !record.count ||
            !advance(aux, record.aux, sizeof(record)))
            return false;
        // A definition can also name inherited versions. Check the full
        // chain without accidentally publishing a new edge for each parent.
        for (unsigned j = 0; j < record.count; ++j) {
            Parent item;
            if (!file_bytes(aux, &item, sizeof(item)) || !name(item.name) ||
                (!j && library && !visit("provide", library, name(item.name))) ||
                (j + 1 < record.count ? !advance(aux, item.next, sizeof(item)) : item.next != 0))
                return false;
        }
        if (i + 1 < verdefs.value ? !advance(at, record.next, sizeof(record)) : record.next != 0)
            return false;
    }
    at = verneed.value;
    for (uint64_t i = 0; i < verneeds.value; ++i) {
        Need record;
        uint64_t aux = at;
        if (!file_bytes(at, &record, sizeof(record)) || record.version != 1 || !record.count ||
            !advance(aux, record.aux, sizeof(record)))
            return false;
        const auto provider = name(record.library);
        if (!provider)
            return false;
        for (unsigned j = 0; j < record.count; ++j) {
            Auxiliary item;
            if (!file_bytes(aux, &item, sizeof(item)) || !name(item.name) ||
                (!(item.flags & 2) && !visit("need", provider, name(item.name))) || // VER_FLG_WEAK
                (j + 1 < record.count ? !advance(aux, item.next, sizeof(item)) : item.next != 0))
                return false;
        }
        if (i + 1 < verneeds.value ? !advance(at, record.next, sizeof(record)) : record.next != 0)
            return false;
    }
    return true;
}
}

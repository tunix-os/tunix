// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/internal/device_names.hpp>

namespace kernel::devtree {
using tunix::devices::Directory;

/// A row is immutable after publication. All directory entries for a device
/// refer to this row. Exact duplicate links are ambiguous and hidden together.
struct Row {
    tunix_device_rule rule{};
    char canonical[48]{}, number[21]{}, uuid[37]{}, partuuid[37]{};
    Directory directory{};
    unsigned hidden = 0;
    bool block = false;

    bool prepare(const tunix_device_record& record) {
        using namespace tunix::devices;
        if (record.id != rule.id || rule.reserved || rule.mode & ~0444u || rule.uid == UINT32_MAX ||
            rule.gid == UINT32_MAX ||
            (rule.alias[0] && !component(rule.alias, sizeof(rule.alias))) ||
            (rule.driver[0] &&
             (!record.candidate[0] || record.kind != TU_DEV_PCI || !driver_name(rule.driver))))
            return false;
        directory = tunix::devices::canonical(record, canonical);
        block = record.kind == TU_DEV_DISK || record.kind == TU_DEV_PARTITION;
        decimal(number, record.id);
        __builtin_memcpy(uuid, record.uuid, sizeof(uuid));
        __builtin_memcpy(partuuid, record.partuuid, sizeof(partuuid));
        return directory != Directory::count;
    }

    const char* name(Directory dir) const {
        if (hidden & (1u << unsigned(dir)))
            return "";
        if (dir == directory)
            return canonical;
        switch (dir) {
        case Directory::id:
            return number;
        case Directory::alias:
            return rule.alias;
        case Directory::uuid:
            return uuid;
        case Directory::partuuid:
            return partuuid;
        default:
            return "";
        }
    }

    /// Sizing and indexing must enumerate exactly the same set of names.
    /// Called only before sorting the index and marking ambiguous aliases.
    template <class Visitor> void each_name(Visitor visit) const {
        for (unsigned i = 0; i < unsigned(Directory::count); ++i) {
            const auto dir = Directory(i);
            const auto* text = name(dir);
            if (*text)
                visit(dir, text);
        }
    }
};

/// Two independent orders. Directory lookup is logarithmic by component.
/// Sequential enumeration uses stable device IDs, never positions in this sort.
struct Name {
    Row* row;
    Directory dir;
    const char* text;

    int compare(Directory other, const char* value) const {
        if (dir != other)
            return dir < other ? -1 : 1;
        const char* p = text;
        while (*p && *p == *value) {
            ++p;
            ++value;
        }
        return int(uint8_t(*p)) - int(uint8_t(*value));
    }

    bool before(const Name& other) const {
        return compare(other.dir, other.text) < 0;
    }

    static void sort(Name* names, size_t count) {
        // Nonrecursive heapsort needs no second allocation or input-dependent
        // kernel stack. Keep original strings for runs of three or more ties.
        auto sift = [&](size_t i, size_t end) {
            auto item = names[i];
            for (auto j = 2 * i + 1; j < end; j = 2 * j + 1) {
                if (j + 1 < end && names[j].before(names[j + 1]))
                    ++j;
                if (!item.before(names[j]))
                    break;
                names[i] = names[j];
                i = j;
            }
            names[i] = item;
        };
        for (size_t i = count / 2; i; --i)
            sift(i - 1, count);
        for (size_t n = count; n > 1; --n) {
            auto last = names[n - 1];
            names[n - 1] = names[0];
            names[0] = last;
            sift(0, n - 1);
        }
        for (size_t i = 1; i < count; ++i) {
            const auto& prev = names[i - 1];
            if (names[i].compare(prev.dir, prev.text) == 0) {
                prev.row->hidden |= 1u << unsigned(prev.dir);
                names[i].row->hidden |= 1u << unsigned(prev.dir);
            }
        }
    }
};
}

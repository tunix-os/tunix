// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <tunix/mount_options.hpp>

namespace tunix::fstab {
/** Six-field fstab parser. Text is decoded in place, including octal escapes.
 * Rows borrow that text. Parse the entire file before performing any mount;
 * syntax/unknown options therefore cannot leave a partially applied prefix.
 * Runtime IO failures can, and callers must report them without blind replay. */
struct Row {
    char *source, *target, *type, *options;
    unsigned dump, pass, flags, specified;
    bool automatic, required;
    size_t line = 0;
};

/** Rows stay in mount order. A second view validates unique targets and
 * then orders the offline checks. Both borrow strings from the caller. */
struct Table {
    Row* rows = nullptr;
    size_t count = 0, error_line = 0;

    Table() = default;
    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;

    ~Table() {
        free(order);
        free(rows);
    }

    /// Visit eligible rows by pass and source order. False stops the walk.
    template <typename F> void check_order(F check) {
        for (size_t i = 0; i < count; ++i) {
            auto& row = *order[i];
            if (row.automatic && row.pass && !check(row))
                return;
        }
    }

private:
    friend bool parse(char*, Table&);
    Row** order = nullptr;
    size_t reserved = 0;

    bool append(const Row& row) {
        if (count == reserved) {
            const auto next = reserved ? 2 * reserved : 8;
            auto* p = static_cast<Row*>(reallocarray(rows, next, sizeof(Row)));
            if (!p)
                return false;
            rows = p;
            reserved = next;
        }
        rows[count++] = row;
        return true;
    }

    static const Row& item(const void* entry) {
        return **static_cast<Row* const*>(entry);
    }

    bool finish() {
        if (!count)
            return true;
        // count already fits in an allocation of Row objects.
        order = static_cast<Row**>(malloc(count * sizeof(Row*)));
        if (!order)
            return false;
        for (size_t i = 0; i < count; ++i)
            order[i] = &rows[i];
        qsort(order, count, sizeof(Row*), [](const void* a, const void* b) {
            const int by_name = strcmp(item(a).target, item(b).target);
            return by_name ? by_name
                           : (item(a).line > item(b).line) - (item(a).line < item(b).line);
        });
        for (size_t i = 1; i < count; ++i)
            if (equal(order[i - 1]->target, order[i]->target)) {
                error_line = order[i]->line;
                return false;
            }
        qsort(order, count, sizeof(Row*), [](const void* a, const void* b) {
            const auto& x = item(a);
            const auto& y = item(b);
            if (x.pass != y.pass)
                return x.pass < y.pass ? -1 : 1;
            return (x.line > y.line) - (x.line < y.line);
        });
        return true;
    }
};

inline bool options(char* value, unsigned& flags, unsigned& specified, bool& automatic,
                    bool& required) {
    flags = specified = 0;
    automatic = required = true;
    if (!*value)
        return false;
    for (char* at = value; *at;) {
        char* end = at;
        while (*end && *end != ',')
            ++end;
        const char saved = *end;
        *end = 0;
        unsigned set = 0, clear = 0;
        bool valid = true;
        if (equal(at, "ro"))
            set = TU_MOUNT_RO;
        else if (equal(at, "rw"))
            clear = TU_MOUNT_RO;
        else if (equal(at, "nosuid"))
            set = TU_MOUNT_NOSUID;
        else if (equal(at, "suid"))
            clear = TU_MOUNT_NOSUID;
        else if (equal(at, "noexec"))
            set = TU_MOUNT_NOEXEC;
        else if (equal(at, "exec"))
            clear = TU_MOUNT_NOEXEC;
        else if (equal(at, "nodev"))
            set = TU_MOUNT_NODEV;
        else if (equal(at, "dev"))
            clear = TU_MOUNT_NODEV;
        else if (equal(at, "auto"))
            automatic = true;
        else if (equal(at, "noauto"))
            automatic = false;
        else if (equal(at, "nofail"))
            required = false;
        else if (equal(at, "fail"))
            required = true;
        // Reads never update atime. Explicit timestamp changes remain available.
        else if (!equal(at, "defaults") && !equal(at, "noatime"))
            valid = journal_option(at, set, clear);
        *end = saved;
        if (!valid || (saved && !end[1]))
            return false;
        flags = (flags | set) & ~clear;
        specified |= set | clear;
        at = saved ? end + 1 : end;
    }
    const auto data = flags & TU_MOUNT_DATA_MASK;
    return !(flags & TU_MOUNT_FAST_COMMIT) || data != TU_MOUNT_DATA_JOURNAL;
}

/// On failure, error_line identifies invalid syntax. Zero means allocation failed.
/// A failed table must not be used to mount or repair any volume.
inline bool parse(char* text, Table& table) {
    free(table.order);
    table.order = nullptr;
    table.count = table.error_line = 0;
    size_t line = 0;
    while (*text) {
        ++line;
        char* end = text;
        while (*end && *end != '\n')
            ++end;
        const bool more = *end;
        *end = 0;
        char* read = text;
        char* write = text;
        char* fields[6]{};
        unsigned count = 0;
        bool valid = true;
        while (*read) {
            while (*read == ' ' || *read == '\t' || *read == '\r')
                ++read;
            if (!*read || *read == '#')
                break;
            if (count == 6) {
                valid = false;
                break;
            }
            fields[count++] = write;
            while (*read && *read != ' ' && *read != '\t' && *read != '\r') {
                if (*read == '\\') {
                    ++read;
                    if (!read[0] || !read[1] || !read[2] || read[0] < '0' || read[0] > '7' ||
                        read[1] < '0' || read[1] > '7' || read[2] < '0' || read[2] > '7') {
                        valid = false;
                        break;
                    }
                    const unsigned value = unsigned(read[0] - '0') * 64 +
                                           unsigned(read[1] - '0') * 8 + unsigned(read[2] - '0');
                    if (!value || value > 255) {
                        valid = false;
                        break;
                    }
                    *write++ = char(value);
                    read += 3;
                } else
                    *write++ = *read++;
            }
            if (!valid)
                break;
            // Consume separators before overwriting the token terminator when
            // no escapes have moved the output cursor behind the input cursor.
            while (*read == ' ' || *read == '\t' || *read == '\r')
                ++read;
            *write++ = 0;
        }
        if (count && valid) {
            valid = count == 6;
            if (valid) {
                Row row{fields[0], fields[1], fields[2], fields[3], 0, 0, 0, 0, true, true};
                valid =
                    row.target[0] == '/' && number(fields[4], row.dump) &&
                    number(fields[5], row.pass) &&
                    options(row.options, row.flags, row.specified, row.automatic, row.required) &&
                    (equal(row.type, "ext4") ||
                     (!(row.flags & TU_MOUNT_JOURNAL_OPTIONS) &&
                      (equal(row.type, "ext2") || equal(row.type, "fat32") ||
                       equal(row.type, "vfat"))));
                row.line = line;
                if (valid && !table.append(row))
                    return false;
            }
        }
        if (!valid) {
            table.error_line = line;
            return false;
        }
        text = more ? end + 1 : end;
    }
    return table.finish();
}
}

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <tunix/mount.h>

namespace tunix::fstab {
/** Six-field fstab parser. Text is decoded in place, including octal escapes.
 * Rows borrow that text. Parse the entire file before performing any mount;
 * syntax/unknown options therefore cannot leave a partially applied prefix.
 * Runtime IO failures can, and callers must report them without blind replay. */
struct Row {
    char *source, *target, *type, *options;
    unsigned dump, pass, flags, specified;
    bool automatic, required;
};

constexpr unsigned capacity = 128;

struct Table {
    Row rows[capacity]{};
    unsigned count = 0, error_line = 0;
};

inline bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

inline bool number(const char* p, unsigned& out) {
    out = 0;
    if (!*p)
        return false;
    while (*p) {
        if (*p < '0' || *p > '9' || out > (UINT32_MAX - unsigned(*p - '0')) / 10)
            return false;
        out = out * 10 + unsigned(*p++ - '0');
    }
    return true;
}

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
        else if (!equal(at, "defaults"))
            valid = false;
        *end = saved;
        if (!valid || (saved && !end[1]))
            return false;
        flags = (flags | set) & ~clear;
        specified |= set | clear;
        at = saved ? end + 1 : end;
    }
    return true;
}

inline bool parse(char* text, Table& table) {
    table.count = table.error_line = 0;
    unsigned line = 0;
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
            valid = count == 6 && table.count < capacity;
            if (valid) {
                Row row{fields[0], fields[1], fields[2], fields[3], 0, 0, 0, 0, true, true};
                valid =
                    row.target[0] == '/' && number(fields[4], row.dump) &&
                    number(fields[5], row.pass) &&
                    options(row.options, row.flags, row.specified, row.automatic, row.required) &&
                    (equal(row.type, "ext2") || equal(row.type, "fat32") ||
                     equal(row.type, "vfat"));
                for (unsigned i = 0; i < table.count && valid; ++i)
                    if (equal(table.rows[i].target, row.target))
                        valid = false;
                if (valid)
                    table.rows[table.count++] = row;
            }
        }
        if (!valid) {
            table.error_line = line;
            return false;
        }
        text = more ? end + 1 : end;
    }
    return true;
}
}

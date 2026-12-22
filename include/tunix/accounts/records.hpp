// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

/** Flat-file account parsing shared by libc and the trusted account manager.
 * Parsers borrow their input; no I/O, allocation, authentication or credentials
 * are involved. Account names describe numeric identities, never grant them. */
namespace tunix::accounts {
struct Text {
    const char* data = nullptr;
    size_t size = 0;
};

inline bool equal(Text a, const char* b) {
    size_t i = 0;
    while (i < a.size && b[i] && a.data[i] == b[i])
        ++i;
    return i == a.size && !b[i];
}

inline bool id(Text text, uint32_t& result) {
    if (!text.size)
        return false;
    uint32_t value = 0;
    for (size_t i = 0; i < text.size; ++i) {
        const unsigned digit = unsigned(text.data[i] - '0');
        if (digit > 9 || value > (UINT32_MAX - 1 - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    result = value;
    return true;
}

/** Split an exact field count; CRLF and a final unterminated line are accepted.
 * Embedded NULs/control characters and extra colons reject the whole record. */
inline bool fields(const char* line, size_t bytes, Text* output, size_t count) {
    if (bytes && line[bytes - 1] == '\n')
        --bytes;
    if (bytes && line[bytes - 1] == '\r')
        --bytes;
    if (!bytes || line[0] == '#')
        return false;
    size_t start = 0, field = 0;
    for (size_t i = 0; i <= bytes; ++i) {
        if (i < bytes && (static_cast<unsigned char>(line[i]) < 32 || line[i] == 127))
            return false;
        if (i == bytes || line[i] == ':') {
            if (field == count)
                return false;
            output[field++] = {line + start, i - start};
            start = i + 1;
        }
    }
    return field == count && output[0].size;
}

struct Passwd {
    Text value[7]; ///< name, marker, UID, GID, description, home, shell.
    uint32_t uid = 0, gid = 0;
};

inline bool passwd(const char* line, size_t bytes, Passwd& result) {
    return fields(line, bytes, result.value, 7) && id(result.value[2], result.uid) &&
           id(result.value[3], result.gid);
}

struct Group {
    Text value[4]; ///< name, marker, GID, comma-separated member names.
    uint32_t gid = 0;
};

inline bool group(const char* line, size_t bytes, Group& result) {
    if (!fields(line, bytes, result.value, 4) || !id(result.value[2], result.gid))
        return false;
    const auto members = result.value[3];
    for (size_t i = 0; i < members.size; ++i)
        if (members.data[i] == ',' && (!i || i + 1 == members.size || members.data[i - 1] == ','))
            return false;
    return true;
}

inline bool member(Text members, const char* name) {
    size_t start = 0;
    for (size_t i = 0; i <= members.size; ++i) {
        if (i == members.size || members.data[i] == ',') {
            if (i > start && equal({members.data + start, i - start}, name))
                return true;
            start = i + 1;
        }
    }
    return false;
}
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>

namespace tunix::loader {
/// Parse $ORIGIN entries. In addition to descendants, accept one specific
/// sibling layout for installed programs under `$ORIGIN/../lib/example`.
/// Consume that prefix here. No parent token reaches VFS resolution.
template <class Visitor> inline bool origin_paths(const char* text, Visitor visit) {
    for (const char* p = text;; ++p) {
        if (*p++ != '$')
            return false;
        const bool braces = *p == '{';
        if (braces)
            ++p;
        for (const char* word = "ORIGIN"; *word; ++word)
            if (*p++ != *word)
                return false;
        if (braces && *p++ != '}')
            return false;
        const bool sibling = p[0] == '/' && p[1] == '.' && p[2] == '.' && p[3] == '/';
        if (sibling) {
            p += 3;
            if (p[1] != 'l' || p[2] != 'i' || p[3] != 'b' || p[4] != '/' || !p[5])
                return false;
        }
        const char* suffix = p;
        while (*p && *p != ':') {
            if (*p++ != '/')
                return false;
            const char* part = p;
            while (*p && *p != ':' && *p != '/') {
                if (*p == '$' || static_cast<unsigned char>(*p) < 32)
                    return false;
                ++p;
            }
            const auto n = p - part;
            if (!n || (part[0] == '.' && (n == 1 || (n == 2 && part[1] == '.'))))
                return false;
        }
        if (!visit(suffix, size_t(p - suffix), sibling))
            return false;
        if (!*p)
            return true;
    }
}

/// Length of the private search prefix in an absolute loader path or a
/// root-relative package member. The caller appends the slash-led suffix.
inline bool origin_prefix(const char* path, bool sibling, size_t& length) {
    length = 0;
    for (size_t i = 0; path[i]; ++i)
        if (path[i] == '/')
            length = i;
    if (!sibling)
        return true;
    size_t begin = length;
    while (begin && path[begin - 1] != '/')
        --begin;
    const auto name = path + begin;
    const auto bytes = length - begin;
    if (!((bytes == 3 && !__builtin_memcmp(name, "bin", 3)) ||
          (bytes == 4 && !__builtin_memcmp(name, "sbin", 4))))
        return false;
    length = begin ? begin - 1 : 0;
    return true;
}

inline bool valid_runpath(const char* text, const char* requester = nullptr) {
    if (!text)
        return false;
    return origin_paths(text, [&](const char*, size_t, bool sibling) {
        size_t ignored;
        return !requester || origin_prefix(requester, sibling, ignored);
    });
}
}

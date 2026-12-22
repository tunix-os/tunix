#pragma once
#include <stddef.h>

namespace tunix::loader {
/// Accept only colon-separated $ORIGIN directories and simple descendants.
/// Empty elements (the current working directory), dot traversal, extra
/// substitutions and absolute search roots cannot enter a native package.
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
        if (!visit(suffix, size_t(p - suffix)))
            return false;
        if (!*p)
            return true;
    }
}

inline bool valid_runpath(const char* text) {
    return text && origin_paths(text, [](const char*, size_t) { return true; });
}
}

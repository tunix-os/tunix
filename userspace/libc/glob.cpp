// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <glob.h>
#include <dirent.h>
#include <fnmatch.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <limits.h>

namespace {
// One frontier per pathname component avoids recursion, retained directory
// descriptors and stack growth proportional to attacker-controlled depth.
struct Paths {
    char** entries = nullptr;
    size_t count = 0;

    ~Paths() {
        clear();
    }

    void clear() {
        for (size_t i = 0; i < count; ++i)
            free(entries[i]);
        free(entries);
        entries = nullptr;
        count = 0;
    }

    bool add(const char* path) {
        if (count == SIZE_MAX / sizeof(char*) - 1)
            return false;
        auto* grown = static_cast<char**>(reallocarray(entries, count + 1, sizeof(char*)));
        if (!grown)
            return false;
        entries = grown;
        auto* copy = strdup(path);
        if (!copy)
            return false;
        entries[count++] = copy;
        return true;
    }
};

int order(const void* a, const void* b) {
    return strcoll(*static_cast<char* const*>(a), *static_cast<char* const*>(b));
}

bool join(char* result, const char* prefix, const char* name) {
    const auto a = strlen(prefix), b = strlen(name);
    const bool slash = a && prefix[a - 1] != '/';
    if (a + b + slash >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    memcpy(result, prefix, a);
    if (slash)
        result[a] = '/';
    memcpy(result + a + slash, name, b + 1);
    return true;
}
}

extern "C" void globfree(glob_t* result) {
    if (result->gl_pathv) {
        for (size_t i = 0; i < result->gl_pathc; ++i)
            free(result->gl_pathv[result->gl_offs + i]);
        free(result->gl_pathv);
    }
    result->gl_pathc = 0;
    result->gl_pathv = nullptr;
}

extern "C" int glob(const char* pattern, int flags, int (*on_error)(const char*, int),
                    glob_t* result) {
    constexpr int supported = GLOB_ERR | GLOB_MARK | GLOB_NOSORT | GLOB_DOOFFS | GLOB_NOCHECK |
                              GLOB_APPEND | GLOB_NOESCAPE;
    if (flags & ~supported) {
        errno = EINVAL;
        return GLOB_ABORTED;
    }
    if (!(flags & GLOB_APPEND)) {
        result->gl_pathc = 0;
        result->gl_pathv = nullptr;
        if (!(flags & GLOB_DOOFFS))
            result->gl_offs = 0;
    }
    const auto report = [&](const char* path, int error) {
        errno = error;
        return (on_error && on_error(path, error)) || (flags & GLOB_ERR);
    };
    // A quoted slash remains a pathname separator. Preserve all other escapes
    // for fnmatch, including paired backslashes preceding a separator.
    char normalized[PATH_MAX];
    size_t normalized_bytes = 0;
    for (size_t i = 0; pattern[i]; ++i) {
        if (normalized_bytes + 2 >= sizeof(normalized)) {
            errno = ENAMETOOLONG;
            return GLOB_ABORTED;
        }
        if (!(flags & GLOB_NOESCAPE) && pattern[i] == '\\' && pattern[i + 1]) {
            if (pattern[i + 1] == '/')
                ++i;
            else {
                normalized[normalized_bytes++] = pattern[i++];
                normalized[normalized_bytes++] = pattern[i];
                continue;
            }
        }
        normalized[normalized_bytes++] = pattern[i];
    }
    normalized[normalized_bytes] = 0;
    Paths current;
    if (!current.add(*normalized == '/' ? "/" : ""))
        return GLOB_NOSPACE;
    const char* cursor = normalized;
    while (*cursor == '/')
        ++cursor;
    if (!*pattern)
        current.clear();
    while (*cursor && current.count) {
        char component[PATH_MAX];
        size_t length = 0;
        while (*cursor && *cursor != '/') {
            if (length + 1 == sizeof(component)) {
                errno = ENAMETOOLONG;
                return GLOB_ABORTED;
            }
            component[length++] = *cursor++;
        }
        component[length] = 0;
        const bool directory_required = *cursor == '/';
        while (*cursor == '/')
            ++cursor;
        bool magic = false;
        for (size_t i = 0; i < length; ++i) {
            if (!(flags & GLOB_NOESCAPE) && component[i] == '\\' && component[i + 1]) {
                ++i;
                continue;
            }
            if (component[i] == '*' || component[i] == '?' || component[i] == '[')
                magic = true;
        }
        Paths next;
        for (size_t i = 0; i < current.count; ++i) {
            const auto* prefix = current.entries[i];
            const auto add = [&](const char* name) -> int {
                char path[PATH_MAX];
                if (!join(path, prefix, name))
                    return GLOB_ABORTED;
                struct stat info;
                if (directory_required || (flags & GLOB_MARK)) {
                    if (stat(path, &info)) {
                        // Dangling symlinks still match unless a directory is required.
                        if (directory_required || lstat(path, &info))
                            return 0;
                    }
                    if (directory_required && !S_ISDIR(info.st_mode))
                        return 0;
                    if (S_ISDIR(info.st_mode) && !*cursor &&
                        ((flags & GLOB_MARK) || directory_required)) {
                        auto used = strlen(path);
                        if (used + 1 >= sizeof(path)) {
                            errno = ENAMETOOLONG;
                            return GLOB_ABORTED;
                        }
                        if (!used || path[used - 1] != '/') {
                            path[used++] = '/';
                            path[used] = 0;
                        }
                    }
                } else if (lstat(path, &info))
                    return 0;
                return next.add(path) ? 0 : GLOB_NOSPACE;
            };
            if (!magic) {
                char literal[PATH_MAX];
                size_t n = 0;
                for (size_t j = 0; j < length; ++j) {
                    if (!(flags & GLOB_NOESCAPE) && component[j] == '\\' && component[j + 1])
                        ++j;
                    literal[n++] = component[j];
                }
                literal[n] = 0;
                const auto error = add(literal);
                if (error)
                    return error;
                continue;
            }
            auto* directory = opendir(*prefix ? prefix : ".");
            if (!directory) {
                const auto error = errno;
                if (report(*prefix ? prefix : ".", error))
                    return GLOB_ABORTED;
                continue;
            }
            int failure = 0;
            for (;;) {
                errno = 0;
                const auto* entry = readdir(directory);
                if (!entry) {
                    if (errno && report(*prefix ? prefix : ".", errno))
                        failure = GLOB_ABORTED;
                    break;
                }
                if (fnmatch(component, entry->d_name,
                            FNM_PERIOD | ((flags & GLOB_NOESCAPE) ? FNM_NOESCAPE : 0)))
                    continue;
                failure = add(entry->d_name);
                if (failure)
                    break;
            }
            const auto error = errno;
            closedir(directory);
            errno = error;
            if (failure)
                return failure;
        }
        current.clear();
        current.entries = next.entries;
        current.count = next.count;
        next.entries = nullptr;
        next.count = 0;
    }
    if (!current.count) {
        if (!(flags & GLOB_NOCHECK))
            return GLOB_NOMATCH;
        if (!current.add(pattern))
            return GLOB_NOSPACE;
    }
    if (!(flags & GLOB_NOSORT) && current.count > 1)
        qsort(current.entries, current.count, sizeof(char*), order);
    const auto old = result->gl_pathc, offset = result->gl_offs;
    constexpr size_t maximum = SIZE_MAX / sizeof(char*);
    if (old >= maximum || offset >= maximum - old || current.count >= maximum - old - offset)
        return GLOB_NOSPACE;
    auto* vector = static_cast<char**>(
        reallocarray(result->gl_pathv, offset + old + current.count + 1, sizeof(char*)));
    if (!vector)
        return GLOB_NOSPACE;
    for (size_t i = 0; i < offset; ++i)
        vector[i] = nullptr;
    for (size_t i = 0; i < current.count; ++i)
        vector[offset + old + i] = current.entries[i];
    result->gl_pathc += current.count;
    vector[offset + result->gl_pathc] = nullptr;
    result->gl_pathv = vector;
    current.count = 0; // String ownership moved to glob_t; release only the temporary vector.
    return 0;
}

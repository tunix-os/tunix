// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdlib.h>
#include <string.h>
#include <locale.h>
#include "wait_internal.hpp"

extern "C" {
char** environ;
extern bool __tunix_secure;
}

namespace {
tunix::sync::Lock environment_lock;
char** owned_vector;

struct Owned {
    Owned* next;
    size_t bytes;

    char* text() {
        return reinterpret_cast<char*>(this + 1);
    }
};

Owned* owned_strings;

struct Guard {
    Guard() {
        environment_lock.lock();
    }

    ~Guard() {
        environment_lock.unlock();
    }
};

bool match(const char* entry, const char* name, size_t length) {
    return !strncmp(entry, name, length) && entry[length] == '=';
}

bool valid(const char* name) {
    if (!name || !*name || strchr(name, '=')) {
        errno = EINVAL;
        return false;
    }
    return true;
}

char* find(const char* name, size_t length) {
    for (auto** entry = environ; entry && *entry; ++entry) {
        if (match(*entry, name, length)) {
            return *entry + length + 1;
        }
    }
    return nullptr;
}

void reclaim() {
    // Application-supplied vectors may still reference owned strings, including
    // interior pointers passed to putenv. Reclaim only unreachable allocations.
    auto** link = &owned_strings;
    while (*link) {
        auto* owned = *link;
        bool reachable = false;
        const auto base = uintptr_t(owned->text());
        for (auto** entry = environ; entry && *entry; ++entry) {
            const auto address = uintptr_t(*entry);
            if (address >= base && address - base < owned->bytes) {
                reachable = true;
                break;
            }
        }
        if (reachable) {
            link = &owned->next;
        } else {
            *link = owned->next;
            free(owned);
        }
    }
}

// All allocations precede publication. No failure can expose a partial vector.
int replace(const char* name, size_t length, char* value, Owned* allocation) {
    size_t count = 0;
    for (auto** entry = environ; entry && *entry; ++entry) {
        if (++count > SIZE_MAX / sizeof(char*) - 2) {
            errno = ENOMEM;
            return -1;
        }
    }
    auto** next = static_cast<char**>(malloc((count + 2) * sizeof(char*)));
    if (!next) {
        return -1;
    }
    size_t used = 0;
    for (auto** entry = environ; entry && *entry; ++entry) {
        if (!match(*entry, name, length)) {
            next[used++] = *entry;
        }
    }
    if (value) {
        next[used++] = value;
    }
    next[used] = nullptr;
    if (allocation) {
        allocation->next = owned_strings;
        owned_strings = allocation;
    }
    auto** previous = owned_vector;
    environ = owned_vector = next;
    free(previous);
    reclaim();
    return 0;
}
}

extern "C" {
// Internal bounded snapshot: callers never retain a getenv pointer across a
// concurrent setenv/unsetenv reclamation. Caller supplies private stack storage.
int __tunix_environment_path(char* output, size_t capacity) {
    Guard guard;
    const char* value = find("PATH", 4);
    if (!value)
        value = "/bin";
    const auto length = strnlen(value, capacity);
    if (length == capacity)
        return ENAMETOOLONG;
    memcpy(output, value, length + 1);
    return 0;
}

int __tunix_timezone_environment(char* output, size_t capacity) {
    Guard guard;
    const char* zone = find("TZ", 2);
    if (!zone)
        return ENOENT; // An explicit empty TZ selects UTC. Only unset TZ follows the machine.
    const auto bytes = strnlen(zone, capacity);
    if (bytes == capacity)
        return ENAMETOOLONG;
    memcpy(output, zone, bytes + 1);
    return 0;
}

int __tunix_locale_encoding(const char*);

int __tunix_locale_environment(unsigned mask) {
    Guard guard;
    const char* names[] = {"LC_CTYPE",   "LC_NUMERIC",  "LC_TIME",
                           "LC_COLLATE", "LC_MONETARY", "LC_MESSAGES"};
    const char* all = find("LC_ALL", 6);
    const char* language = find("LANG", 4);
    unsigned result = 0;
    for (int i = 0; i < LC_ALL; ++i) {
        if (!(mask & (1u << i))) {
            continue;
        }
        const char* selected = all && *all ? all : find(names[i], strlen(names[i]));
        if (!selected || !*selected) {
            selected = language && *language ? language : "C";
        }
        const int mode = __tunix_locale_encoding(selected);
        if (mode < 0)
            return -1;
        result |= unsigned(mode) << i;
    }
    return int(result);
}

void __tunix_environment_startup(char** initial) {
    if (__tunix_secure && initial) {
        // Scrub loader/locale/shell control variables before any application
        // constructor. The native loader already ignores environment search paths.
        unsigned used = 0;
        for (unsigned i = 0; initial[i]; ++i) {
            const char* value = initial[i];
            bool unsafe = !strncmp(value, "LD_", 3);
            const char* names[] = {"IFS",     "ENV",     "BASH_ENV",     "GCONV_PATH",
                                   "LOCPATH", "NLSPATH", "MALLOC_TRACE", "TZDIR"};
            for (auto name : names)
                unsafe |= match(value, name, strlen(name));
            if (!unsafe)
                initial[used++] = initial[i];
        }
        initial[used] = nullptr;
    }
    environ = initial;
}

char* secure_getenv(const char* name) {
    return __tunix_secure ? nullptr : getenv(name);
}

void __tunix_environment_prefork() {
    environment_lock.lock();
}

void __tunix_environment_postfork(long result) {
    if (!result) {
        __atomic_store_n(&environment_lock.state, 0, __ATOMIC_RELEASE);
    } else {
        environment_lock.unlock();
    }
}

char* getenv(const char* name) {
    const int saved = errno;
    char* result = nullptr;
    if (name && *name && !strchr(name, '=')) {
        Guard guard;
        result = find(name, strlen(name));
    }
    errno = saved;
    return result;
}

int setenv(const char* name, const char* value, int overwrite) {
    if (!valid(name) || !value) {
        errno = EINVAL;
        return -1;
    }
    Guard guard;
    const size_t length = strlen(name), bytes = strlen(value);
    if (!overwrite && find(name, length)) {
        return 0;
    }
    size_t total;
    if (__builtin_add_overflow(length, bytes, &total) ||
        __builtin_add_overflow(total, sizeof(Owned) + size_t(2), &total)) {
        errno = ENOMEM;
        return -1;
    }
    auto* owned = static_cast<Owned*>(malloc(total));
    if (!owned) {
        return -1;
    }
    owned->bytes = length + bytes + 2;
    char* text = owned->text();
    memcpy(text, name, length);
    text[length] = '=';
    memcpy(text + length + 1, value, bytes + 1);
    const int result = replace(name, length, text, owned);
    if (result) {
        free(owned);
    }
    return result;
}

int unsetenv(const char* name) {
    if (!valid(name)) {
        return -1;
    }
    Guard guard;
    const size_t length = strlen(name);
    if (!find(name, length)) {
        return 0;
    }
    return replace(name, length, nullptr, nullptr);
}

int putenv(char* text) {
    if (!text) {
        errno = EINVAL;
        return -1;
    }
    char* equal = strchr(text, '=');
    if (!equal) {
        return unsetenv(text);
    }
    if (equal == text) {
        errno = EINVAL;
        return -1;
    }
    Guard guard;
    return replace(text, size_t(equal - text), text, nullptr);
}

int clearenv() {
    Guard guard;
    environ = nullptr;
    free(owned_vector);
    owned_vector = nullptr;
    reclaim();
    return 0;
}
}

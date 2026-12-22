// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <string.h>

extern "C" void* memccpy(void* destination, const void* source, int c, size_t count) {
    const auto* end = static_cast<const unsigned char*>(memchr(source, c, count));
    const auto copied = end ? size_t(end - static_cast<const unsigned char*>(source)) + 1 : count;
    memcpy(destination, source, copied);
    return end ? static_cast<unsigned char*>(destination) + copied : nullptr;
}

extern "C" void* memmem(const void* haystack, size_t size, const void* needle, size_t length) {
    const auto* h = static_cast<const unsigned char*>(haystack);
    const auto* n = static_cast<const unsigned char*>(needle);
    if (!length)
        return const_cast<void*>(haystack);
    if (length > size)
        return nullptr;
    // Allocation-free bounded search; first-byte scans use the selected SIMD
    // primitive. Worst-case repetitive inputs remain quadratic in needle size.
    size_t remaining = size - length + 1;
    while (remaining) {
        const auto* candidate = static_cast<const unsigned char*>(memchr(h, *n, remaining));
        if (!candidate)
            return nullptr;
        remaining -= size_t(candidate - h);
        if (!memcmp(candidate, n, length))
            return const_cast<unsigned char*>(candidate);
        h = candidate + 1;
        --remaining;
    }
    return nullptr;
}

extern "C" size_t strlcpy(char* destination, const char* source, size_t size) {
    const auto length = strlen(source);
    if (size) {
        const auto copied = length < size - 1 ? length : size - 1;
        memcpy(destination, source, copied);
        destination[copied] = 0;
    }
    return length;
}

extern "C" size_t strlcat(char* destination, const char* source, size_t size) {
    const auto used = strnlen(destination, size);
    const auto length = strlen(source);
    if (used < size)
        strlcpy(destination + used, source, size - used);
    return used + length;
}

extern "C" int strerror_r(int number, char* buffer, size_t size) {
    const auto saved = errno;
    const auto* message = strerror(number);
    const auto length = strlen(message);
    const bool unknown = !strcmp(message, "Unknown error");
    if (size)
        strlcpy(buffer, message, size);
    errno = saved;
    return size <= length ? ERANGE : unknown ? EINVAL : 0;
}

extern "C" char* strtok(char* text, const char* separators) {
    static thread_local char* cursor;
    return strtok_r(text, separators, &cursor);
}

extern "C" void explicit_bzero(void* memory, size_t size) {
    memset(memory, 0, size);
    // Keep the selected fast memset while making its stores observable to the
    // optimizer, including GCC full LTO. This does not promise cache eviction.
    asm volatile("" : : "r"(memory) : "memory");
}

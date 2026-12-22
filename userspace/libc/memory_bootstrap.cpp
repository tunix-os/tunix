// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stddef.h>
#include <stdint.h>
extern "C" {
size_t strlen(const char* p) {
    size_t n = 0;
    while (p[n])
        ++n;
    return n;
}

void* memcpy(void* d, const void* s, size_t n) {
    auto* dst = static_cast<uint8_t*>(d);
    auto* src = static_cast<const uint8_t*>(s);
    for (size_t i = 0; i < n; ++i)
        dst[i] = src[i];
    return d;
}

void* memset(void* d, int v, size_t n) {
    auto* dst = static_cast<uint8_t*>(d);
    for (size_t i = 0; i < n; ++i)
        dst[i] = v;
    return d;
}

void* memmove(void* d, const void* s, size_t n) {
    auto* dst = static_cast<uint8_t*>(d);
    auto* src = static_cast<const uint8_t*>(s);
    if (dst < src)
        return memcpy(d, s, n);
    while (n) {
        --n;
        dst[n] = src[n];
    }
    return d;
}
}

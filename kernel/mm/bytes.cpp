// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stddef.h>
#include <stdint.h>

// Freestanding C++ may lower large aggregate operations to these symbols even
// with -mgeneral-regs-only. REP uses no extended state and obeys the SysV DF=0
// contract on every normal/interrupt entry.
extern "C" void* memset(void* destination, int value, size_t bytes) {
    void* result = destination;
    asm volatile("rep stosb" : "+D"(destination), "+c"(bytes) : "a"(uint8_t(value)) : "memory");
    return result;
}

extern "C" void* memcpy(void* destination, const void* source, size_t bytes) {
    void* result = destination;
    asm volatile("rep movsb" : "+D"(destination), "+S"(source), "+c"(bytes) : : "memory");
    return result;
}

extern "C" void* memmove(void* destination, const void* source, size_t bytes) {
    if (reinterpret_cast<uintptr_t>(destination) <= reinterpret_cast<uintptr_t>(source))
        return memcpy(destination, source, bytes);
    auto* d = static_cast<uint8_t*>(destination);
    auto* s = static_cast<const uint8_t*>(source);
    while (bytes) {
        --bytes;
        d[bytes] = s[bytes];
    }
    return destination;
}

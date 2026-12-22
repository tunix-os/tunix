// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

// Low-level register access only: callers supply privilege, valid register
// selection, lifetime, and any device-specific ordering requirements.
namespace kernel::x86 {
inline uint64_t rdmsr(uint32_t index) {
    uint32_t a, d;
    asm volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(index));
    return a | uint64_t(d) << 32;
}

inline void wrmsr(uint32_t index, uint64_t value) {
    asm volatile("wrmsr"
                 :
                 : "c"(index), "a"(uint32_t(value)), "d"(uint32_t(value >> 32))
                 : "memory");
}

inline void out8(uint16_t port, uint8_t value) {
    asm volatile("outb %0,%1" : : "a"(value), "Nd"(port) : "memory");
}

inline uint8_t in8(uint16_t port) {
    uint8_t v;
    asm volatile("inb %1,%0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

inline uint32_t in32(uint16_t port) {
    uint32_t v;
    asm volatile("inl %1,%0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

inline void pause() {
    asm volatile("pause" : : : "memory");
}

inline void enable_interrupts() {
    asm volatile("sti" : : : "memory");
}

inline void disable_interrupts() {
    asm volatile("cli" : : : "memory");
}
}

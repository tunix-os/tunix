// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/serial.hpp>
#include <kernel/diagnostic.hpp>
#include <stdint.h>

namespace {
constexpr uint16_t com1 = 0x3f8;
#if TUNIX_DIAGNOSTIC_BOOT || TUNIX_HARDWARE_SURVEY
bool unavailable;
#endif

void out(uint16_t port, uint8_t value) {
    asm volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

uint8_t in(uint16_t port) {
    uint8_t value;
    asm volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

// COM1 is polled so output works before IRQ routing or deferred workers
// exist. Wait for transmit-buffer availability before writing the next byte.
void put(char c) {
#if TUNIX_DIAGNOSTIC_BOOT || TUNIX_HARDWARE_SURVEY
    // Physical preflight depends on the screen, never on an attached UART.
    // Bound polling without a clock/GS dependency and retire this optional sink
    // after its first timeout. Later writes then have constant small overhead.
    if (__atomic_load_n(&unavailable, __ATOMIC_RELAXED))
        return;
    for (unsigned attempt = 0; attempt < 4096; ++attempt) {
        if (in(com1 + 5) & 0x20) {
            out(com1, static_cast<uint8_t>(c));
            return;
        }
        asm volatile("pause");
    }
    __atomic_store_n(&unavailable, true, __ATOMIC_RELAXED);
#else
    while ((in(com1 + 5) & 0x20) == 0) {
        asm volatile("pause");
    }
    out(com1, static_cast<uint8_t>(c));
#endif
}
}

namespace kernel::serial {
void write_raw(const char* text) {
    for (; *text; ++text)
        put(*text);
}

void initialize() {
    out(com1 + 1, 0);    // interrupts disabled
    out(com1 + 3, 0x80); // divisor latch
    out(com1, 1);        // 115200 baud
    out(com1 + 1, 0);
    out(com1 + 3, 0x03); // 8 data bits, no parity, 1 stop bit
    out(com1 + 2, 0xc7); // FIFO enabled and cleared
    out(com1 + 4, 0x03); // DTR and RTS
}

// Translate kernel newlines to the CR/LF pair expected by serial terminals.
// The VGA sink independently interprets the original text controls.
void write(const char* text, console::Color color) {
    color = console::normalize_color(color);
    const bool colored = color != console::Color::light_gray && *text;
    if (colored) {
        // ANSI order differs from VGA's RGB bit order. Scope the terminal style
        // to this span and reset afterward so ordinary output stays unchanged.
        static constexpr const char* sequences[] = {
            "\033[30m", "\033[34m", "\033[32m", "\033[36m", "\033[31m", "\033[35m",
            "\033[33m", "\033[37m", "\033[90m", "\033[94m", "\033[92m", "\033[96m",
            "\033[91m", "\033[95m", "\033[93m", "\033[97m",
        };
        for (const auto* code = sequences[uint8_t(color)]; *code; ++code)
            put(*code);
    }
    for (; *text; ++text) {
        if (*text == '\n') {
            put('\r');
        }
        put(*text);
    }
    if (colored)
        for (const auto* code = "\033[0m"; *code; ++code)
            put(*code);
}
}

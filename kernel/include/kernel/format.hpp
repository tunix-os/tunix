// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdarg.h>
#include <stdint.h>

namespace kernel::format {
// The console and retained log use exactly the same small kernel format set.
// Returning false from emit stops work immediately (bounded retained messages).
template <class Emit> bool write(const char* format, va_list args, Emit emit) {
    auto text = [&](const char* value) {
        if (!value)
            value = "(null)";
        for (; *value; ++value)
            if (!emit(*value))
                return false;
        return true;
    };
    auto integer = [&](uint64_t value, unsigned base) {
        char digits[64];
        unsigned count = 0;
        do {
            digits[count++] = "0123456789abcdef"[value % base];
            value /= base;
        } while (value);
        while (count)
            if (!emit(digits[--count]))
                return false;
        return true;
    };
    for (; *format; ++format) {
        if (*format != '%') {
            if (!emit(*format))
                return false;
            continue;
        }
        if (!*++format)
            break;
        switch (*format) {
        case 's':
            if (!text(va_arg(args, const char*)))
                return false;
            break;
        case 'c':
            if (!emit(char(va_arg(args, int))))
                return false;
            break;
        case 'u':
            if (!integer(va_arg(args, uint64_t), 10))
                return false;
            break;
        case 'x':
            if (!text("0x") || !integer(va_arg(args, uint64_t), 16))
                return false;
            break;
        case 'p':
            if (!text("0x") || !integer(reinterpret_cast<uintptr_t>(va_arg(args, void*)), 16))
                return false;
            break;
        case '%':
            if (!emit('%'))
                return false;
            break;
        default:
            if (!emit('?'))
                return false;
            break;
        }
    }
    return true;
}
}

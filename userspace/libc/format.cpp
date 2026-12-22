// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include "format_internal.h"
#include "scan_internal.h"
#include "wide_internal.hpp"

namespace {
struct Buffer {
    char* bytes;
    size_t capacity, used;
};

struct WideBuffer {
    wchar_t* text;
    size_t used, limit;
    bool input_utf8;
};

int emit(void* context, const char* text, size_t size) {
    auto& output = *static_cast<Buffer*>(context);
    size_t copied = output.capacity ? output.capacity - 1 - output.used : 0;
    if (copied > size) {
        copied = size;
    }
    if (copied) {
        memcpy(output.bytes + output.used, text, copied);
        output.used += copied;
    }
    return 0; // Truncation is not a formatting error.
}

int format(char* output, size_t capacity, const char* text, va_list args) {
    Buffer buffer{output, capacity, 0};
    tunix_format_sink sink{&buffer, emit, 0, MB_CUR_MAX > 1};
    const int result = __tunix_format(&sink, text, args);
    if (capacity) {
        output[buffer.used] = 0;
    }
    return result;
}
}

extern "C" {
int vswscanf(const wchar_t* text, const wchar_t* format, va_list args) {
    return __tunix_scan_wstring(text, format, MB_CUR_MAX > 1, args);
}

int swscanf(const wchar_t* text, const wchar_t* format, ...) {
    va_list args;
    va_start(args, format);
    const int result = vswscanf(text, format, args);
    va_end(args);
    return result;
}

int vsnprintf(char* output, size_t capacity, const char* text, va_list args) {
    if (capacity > INT_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return format(output, capacity, text, args);
}

int snprintf(char* output, size_t capacity, const char* text, ...) {
    va_list args;
    va_start(args, text);
    const int result = vsnprintf(output, capacity, text, args);
    va_end(args);
    return result;
}

int vsprintf(char* output, const char* text, va_list args) {
    return format(output, SIZE_MAX, text, args);
}

int sprintf(char* output, const char* text, ...) {
    va_list args;
    va_start(args, text);
    const int result = vsprintf(output, text, args);
    va_end(args);
    return result;
}

int fprintf(FILE* file, const char* text, ...) {
    va_list args;
    va_start(args, text);
    const int result = vfprintf(file, text, args);
    va_end(args);
    return result;
}

int vprintf(const char* text, va_list args) {
    return vfprintf(stdout, text, args);
}

int vswprintf(wchar_t* output, size_t size, const wchar_t* text, va_list args) {
    if (!size || size > INT_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    WideBuffer buffer{output, 0, size - 1, MB_CUR_MAX > 1};
    tunix_wformat_sink sink{&buffer,
                            [](void* context, const wchar_t* input, size_t count) {
                                auto& output = *static_cast<WideBuffer*>(context);
                                if (count > output.limit - output.used) {
                                    errno = EOVERFLOW;
                                    return -1;
                                }
                                wmemcpy(output.text + output.used, input, count);
                                output.used += count;
                                return 0;
                            },
                            [](void* context, wchar_t* value, const char* input) {
                                return tunix::wide::format_decode(
                                    value, input, static_cast<WideBuffer*>(context)->input_utf8);
                            },
                            nullptr};
    const int result = __tunix_wformat(&sink, text, args);
    output[buffer.used] = L'\0';
    return result;
}

int swprintf(wchar_t* output, size_t size, const wchar_t* text, ...) {
    va_list args;
    va_start(args, text);
    const int result = vswprintf(output, size, text, args);
    va_end(args);
    return result;
}

int fwprintf(FILE* file, const wchar_t* text, ...) {
    va_list args;
    va_start(args, text);
    const int result = vfwprintf(file, text, args);
    va_end(args);
    return result;
}

int vwprintf(const wchar_t* text, va_list args) {
    return vfwprintf(stdout, text, args);
}

int wprintf(const wchar_t* text, ...) {
    va_list args;
    va_start(args, text);
    const int result = vfwprintf(stdout, text, args);
    va_end(args);
    return result;
}

int printf(const char* text, ...) {
    va_list args;
    va_start(args, text);
    const int result = vfprintf(stdout, text, args);
    va_end(args);
    return result;
}

void perror(const char* prefix) {
    const int saved = errno;
    fprintf(stderr, "%s%s%s\n", prefix ? prefix : "", prefix && *prefix ? ": " : "",
            strerror(saved));
    errno = saved;
}
}

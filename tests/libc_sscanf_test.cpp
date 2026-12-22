// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <cassert>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cstdint>
#include <string>
#include <initializer_list>
#include <sys/mman.h>
#include "../userspace/libc/scan_internal.h"

// Host glibc's header redirects sscanf to __isoc99_sscanf. Call the actual
// native symbol explicitly so differential tests exercise both implementations.
extern "C" int native_scan(const char*, const char*, ...) asm("sscanf");

static int stream_scan(FILE* stream, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int result = __tunix_scan_stream(
        stream, [](void* value) { return fgetc(static_cast<FILE*>(value)); },
        [](void* value, int byte) { assert(ungetc(byte, static_cast<FILE*>(value)) == byte); },
        format, args);
    va_end(args);
    return result;
}

static int wide_scan(const wchar_t* text, const wchar_t* format, ...) {
    va_list args;
    va_start(args, format);
    const int result = __tunix_scan_wstring(text, format, 1, args);
    va_end(args);
    return result;
}

struct CountedWideStream {
    const wchar_t* cursor;
    unsigned reads, restores;
};

static int wide_stream_scan(CountedWideStream& stream, const wchar_t* format, ...) {
    va_list args;
    va_start(args, format);
    const int result = __tunix_scan_wstream(
        &stream,
        [](void* context) {
            auto& stream = *static_cast<CountedWideStream*>(context);
            ++stream.reads;
            return *stream.cursor ? int(*stream.cursor++) : -1;
        },
        [](void* context, int value) {
            auto& stream = *static_cast<CountedWideStream*>(context);
            ++stream.restores;
            assert(*--stream.cursor == value);
        },
        format, 1, args);
    va_end(args);
    return result;
}

static void wide_tests() {
    wchar_t wide[8]{};
    char bytes[20]{};
    int number = 0, position = -1;
    assert(wide_scan(L"17\u03bb \u00e9\U0001f642Z", L"%d%lc %2s%n", &number, wide, bytes,
                     &position) == 3);
    assert(number == 17 && wide[0] == L'\u03bb' && position == 6);
    assert(!strcmp(bytes, "\xc3\xa9\xf0\x9f\x99\x82"));
    assert(wide_scan(L"\u03bb\u03bc\u03bd X", L"%2l[\u03bb-\u03bd]%n", wide, &position) == 1);
    assert(!wcscmp(wide, L"\u03bb\u03bc") && position == 2);
    assert(wide_scan(L"]-X", L"%l[]-]%lc", wide, wide + 4) == 2);
    assert(!wcscmp(wide, L"]-") && wide[4] == L'X');
    assert(wide_scan(L"\u03b1X!", L"%l[^X]%*lc%n", wide, &position) == 1);
    assert(wide[0] == L'\u03b1' && wide[1] == 0 && position == 2);
    wchar_t* allocated = nullptr;
    assert(wide_scan(L"\u03bb\u03bc next", L"%mls", &allocated) == 1);
    assert(!wcscmp(allocated, L"\u03bb\u03bc"));
    free(allocated);
    const std::wstring long_word(70000, L'\u03bb');
    assert(wide_scan(long_word.c_str(), L"%mls", &allocated) == 1);
    assert(!wcscmp(allocated, long_word.c_str()));
    free(allocated);
    char* allocated_bytes = nullptr;
    assert(wide_scan(L"\U0001f642X", L"%mc", &allocated_bytes) == 1);
    assert(!memcmp(allocated_bytes, "\xf0\x9f\x99\x82", 4));
    free(allocated_bytes);
    assert(wide_scan(L"ab", L"%3lc", wide) == 0);
    assert(wide_scan(L"", L"%lc", wide) == EOF);
    assert(wide_scan(L"\u03bb", L"%d", &number) == 0);
    assert(wide_scan(L"11 29", L"%2$d %1$d", &number, &position) == 2);
    assert(number == 29 && position == 11);
    CountedWideStream source{L"13 17\u03bb", 0, 0};
    int next;
    assert(wide_stream_scan(source, L"%d%d%n", &number, &next, &position) == 2);
    assert(number == 13 && next == 17 && position == 5);
    assert(source.reads == 6 && source.restores == 1 && *source.cursor == L'\u03bb');

    auto* guard =
        static_cast<wchar_t*>(mmap(nullptr, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(guard != MAP_FAILED && !mprotect(guard, 4096, PROT_READ | PROT_WRITE));
    auto* boundary = guard + 4096 / sizeof(wchar_t);
    uint32_t state = 0x10392043;
    for (int i = 0; i < 2048; ++i) {
        state = state * 1664525u + 1013904223u;
        wchar_t text[64];
        const int length =
            std::swprintf(text, 64, L"%08x %.12a\u03bb", state, double(state) / 31.0);
        auto* input = boundary - length - 1;
        wmemcpy(input, text, length + 1);
        unsigned a, b;
        double x, y;
        int end_a, end_b;
        assert(wide_scan(input, L"%x %la%n", &a, &x, &end_a) == 2);
        assert(std::swscanf(input, L"%x %la%n", &b, &y, &end_b) == 2);
        assert(a == b && x == y && end_a == end_b && end_a == length - 1);
    }
    boundary[-2] = L'%';
    boundary[-1] = 0;
    assert(wide_scan(L"x", boundary - 2) == EOF);
    assert(!munmap(guard, 8192));
}

int main() {
    FILE* file = tmpfile();
    assert(file);
    const char data[] = "17 fe 1.25,\0tail";
    assert(fwrite(data, 1, sizeof(data), file) == sizeof(data));
    rewind(file);
    int decimal, scanned_bytes;
    unsigned hexadecimal;
    double fraction;
    assert(stream_scan(file, "%d %x %lf%n", &decimal, &hexadecimal, &fraction, &scanned_bytes) ==
           3);
    assert(decimal == 17 && hexadecimal == 254 && fraction == 1.25 && scanned_bytes == 10);
    assert(fgetc(file) == ',' && fgetc(file) == 0);
    char remaining[8];
    assert(stream_scan(file, "%4s", remaining) == 1 && !strcmp(remaining, "tail"));
    assert(fgetc(file) == 0 && stream_scan(file, "%d", &decimal) == EOF);
    assert(!fclose(file));
    int integer = 0, consumed = -1;
    unsigned hex = 0;
    char word[8]{};
    assert(native_scan(" -42 / fe / abc!", "%d / %x / %3[a-z]%n", &integer, &hex, word,
                       &consumed) == 3);
    assert(integer == -42 && hex == 254 && !strcmp(word, "abc") && consumed == 15);
    assert(native_scan("", "%d", &integer) == EOF);
    assert(native_scan("x", "%d", &integer) == 0);
    assert(native_scan("x", "x%n", &consumed) == 0 && consumed == 1);
    assert(native_scan("1234", "%2d%n", &integer, &consumed) == 1 && integer == 12 &&
           consumed == 2);
    char* allocated = nullptr;
    assert(native_scan("owned tail", "%ms", &allocated) == 1 && !strcmp(allocated, "owned"));
    free(allocated);
    assert(native_scan("17 23", "%*d%d", &integer) == 1 && integer == 23);
    char bytes[3]{};
    assert(native_scan("abc", "%3c", bytes) == 1 && !memcmp(bytes, "abc", 3));
    assert(native_scan("ab", "%3c", bytes) == 0);

    const char* cases[] = {"", "-", "0", "+12.5x", "1e+", "0x1.8p2!", "nan", "inf", ".3"};
    auto* guard =
        static_cast<char*>(mmap(nullptr, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(guard != MAP_FAILED && !mprotect(guard, 4096, PROT_READ | PROT_WRITE));
    for (auto* text : cases) {
        const auto length = strlen(text) + 1;
        char* input = guard + 4096 - length;
        memcpy(input, text, length);
        for (const char* format : {"%lf%n", "%3lf%n", "%1lf%n"}) {
            double a = 0, b = 0;
            int end_a = -1, end_b = -1;
            const int na = native_scan(input, format, &a, &end_a);
            const int nb = std::sscanf(input, format, &b, &end_b);
            assert(na == nb && end_a == end_b);
            assert((a != a && b != b) || !memcmp(&a, &b, sizeof(a)));
        }
    }
    assert(!munmap(guard, 8192));
    wide_tests();
    puts("PASS: native string scanning widths/scansets/allocation/EOF/guard pages");
    puts("PASS: wide scanner text, numeric differential, allocation and protected boundaries");
}

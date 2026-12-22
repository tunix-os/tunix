// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdlib.h>
#include <ctype.h>
#include <limits.h>
#include <inttypes.h>
#include "scan_internal.h"

extern "C" {
int isascii(int c) {
    return unsigned(c) < 128;
}

int toascii(int c) {
    return c & 127;
}

// C and C.UTF-8 classify individual bytes identically. Wide classification
// uses the explicit locale after converting a multibyte character.
#define TUNIX_CTYPE_LOCALE(function)                                                               \
    int function##_l(int c, locale_t) {                                                            \
        return function(c);                                                                        \
    }
TUNIX_CTYPE_LOCALE(isalnum)
TUNIX_CTYPE_LOCALE(isalpha)
TUNIX_CTYPE_LOCALE(isblank)
TUNIX_CTYPE_LOCALE(iscntrl)
TUNIX_CTYPE_LOCALE(isdigit)
TUNIX_CTYPE_LOCALE(isgraph)
TUNIX_CTYPE_LOCALE(islower)
TUNIX_CTYPE_LOCALE(isprint)
TUNIX_CTYPE_LOCALE(ispunct)
TUNIX_CTYPE_LOCALE(isspace)
TUNIX_CTYPE_LOCALE(isupper)
TUNIX_CTYPE_LOCALE(isxdigit)
TUNIX_CTYPE_LOCALE(tolower)
TUNIX_CTYPE_LOCALE(toupper)
#undef TUNIX_CTYPE_LOCALE

int isalpha(int c) {
    return (unsigned(c) | 32) - 'a' < 26;
}

int isdigit(int c) {
    return unsigned(c) - '0' < 10;
}

int isalnum(int c) {
    return isalpha(c) || isdigit(c);
}

int isblank(int c) {
    return c == ' ' || c == '\t';
}

int iscntrl(int c) {
    return unsigned(c) < 32 || c == 127;
}

int isgraph(int c) {
    return unsigned(c) - 33 < 94;
}

int islower(int c) {
    return unsigned(c) - 'a' < 26;
}

int isprint(int c) {
    return unsigned(c) - 32 < 95;
}

int ispunct(int c) {
    return isgraph(c) && !isalnum(c);
}

int isspace(int c) {
    return c == ' ' || unsigned(c) - '\t' < 5;
}

int isupper(int c) {
    return unsigned(c) - 'A' < 26;
}

int isxdigit(int c) {
    return isdigit(c) || (unsigned(c) | 32) - 'a' < 6;
}

int tolower(int c) {
    return isupper(c) ? c | 32 : c;
}

int toupper(int c) {
    return islower(c) ? c & ~32 : c;
}
}

namespace {
unsigned digit(unsigned char c) {
    if (isdigit(c)) {
        return c - '0';
    }
    return (unsigned(c) | 32) - 'a' < 26 ? (unsigned(c) | 32) - 'a' + 10 : 255;
}

struct Integer {
    unsigned long long value;
    bool negative, overflow;
};

Integer parse(const char* text, char** end, int base, bool signed_result) {
    if (end) {
        *end = const_cast<char*>(text);
    }
    if (base < 0 || base == 1 || base > 36) {
        errno = EINVAL;
        return {};
    }
    const char* cursor = text;
    while (isspace(static_cast<unsigned char>(*cursor))) {
        ++cursor;
    }
    bool negative = *cursor == '-';
    if (*cursor == '-' || *cursor == '+') {
        ++cursor;
    }
    if ((!base || base == 16) && cursor[0] == '0' && (cursor[1] == 'x' || cursor[1] == 'X') &&
        digit(cursor[2]) < 16) {
        base = 16;
        cursor += 2;
    }
    if (!base) {
        base = *cursor == '0' ? 8 : 10;
    }
    const char* first = cursor;
    const auto limit = signed_result ? (unsigned long long)LLONG_MAX + negative : ULLONG_MAX;
    const auto cutoff = limit / unsigned(base);
    const auto remainder = limit % unsigned(base);
    Integer result{0, negative, false};
    for (unsigned value; (value = digit(*cursor)) < unsigned(base); ++cursor) {
        if (result.value > cutoff || (result.value == cutoff && value > remainder)) {
            result.overflow = true;
        } else if (!result.overflow) {
            result.value = result.value * unsigned(base) + value;
        }
    }
    if (cursor != first && end) {
        *end = const_cast<char*>(cursor);
    }
    if (result.overflow) {
        result.value = limit;
        errno = ERANGE;
    }
    return result;
}
}

extern "C" {
unsigned long long strtoull(const char* text, char** end, int base) {
    auto result = parse(text, end, base, false);
    return result.negative && !result.overflow ? 0ull - result.value : result.value;
}

long long strtoll(const char* text, char** end, int base) {
    auto result = parse(text, end, base, true);
    return result.negative && result.value ? -static_cast<long long>(result.value - 1) - 1
                                           : static_cast<long long>(result.value);
}

long strtol(const char* text, char** end, int base) {
    return strtoll(text, end, base);
}

unsigned long strtoul(const char* text, char** end, int base) {
    return strtoull(text, end, base);
}

intmax_t strtoimax(const char* text, char** end, int base) {
    return strtoll(text, end, base);
}

uintmax_t strtoumax(const char* text, char** end, int base) {
    return strtoull(text, end, base);
}

int atoi(const char* text) {
    return int(strtol(text, nullptr, 10));
}

long atol(const char* text) {
    return strtol(text, nullptr, 10);
}

long long atoll(const char* text) {
    return strtoll(text, nullptr, 10);
}

intmax_t imaxabs(intmax_t value) {
    return value < 0 ? -value : value;
}

imaxdiv_t imaxdiv(intmax_t n, intmax_t d) {
    return {n / d, n % d};
}
}

extern "C" float strtof(const char* text, char** end) {
    return __tunix_strtox(text, end, 0);
}

extern "C" double strtod(const char* text, char** end) {
    return __tunix_strtox(text, end, 1);
}

extern "C" long double strtold(const char* text, char** end) {
    return __tunix_strtox(text, end, 2);
}

extern "C" double atof(const char* text) {
    return strtod(text, nullptr);
}

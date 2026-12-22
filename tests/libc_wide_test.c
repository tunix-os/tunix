// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Production C/POSIX conversion and wide storage under host sanitizers. */
#include <wchar.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <wctype.h>
#include <stdbool.h>
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x))                                                                                  \
            return __LINE__;                                                                       \
    } while (0)

static size_t encoding_width = 1;

size_t __tunix_mb_cur_max(void) {
    return encoding_width;
}

static char plain_locale, utf8_locale;

bool __tunix_locale_utf8(locale_t locale) {
    return locale == (locale_t)&utf8_locale;
}

int main(void) {
    mbstate_t state = {0};
    wchar_t w = 0, wide[16];
    char bytes[16];
    for (unsigned c = 0; c < 128; ++c) {
        char byte = c;
        CHECK(mbrtowc(&w, &byte, 1, &state) == (c != 0) && w == (wchar_t)c);
        CHECK(wcrtomb(bytes, w, &state) == 1 && *bytes == byte && mbsinit(&state));
        CHECK(btowc(c) == c && wctob(c) == (int)c);
    }
    for (unsigned c = 128; c < 256; ++c) {
        char byte = c;
        w = 77;
        CHECK(mbrtowc(&w, &byte, 1, &state) == (size_t)-1 && errno == EILSEQ && w == 77);
        CHECK(wcrtomb(bytes, c, &state) == (size_t)-1 && errno == EILSEQ);
    }
    CHECK(mbrtowc(&w, NULL, 0, &state) == 0 && mbrtowc(&w, "a", 0, &state) == (size_t)-2);
    CHECK(wcrtomb(NULL, L'x', &state) == 1 && wctomb(NULL, L'x') == 0);
    const char* input = "abc";
    CHECK(mbsrtowcs(NULL, &input, 0, &state) == 3 && !strcmp(input, "abc"));
    CHECK(mbsrtowcs(wide, &input, 2, &state) == 2 && !strcmp(input, "c"));
    CHECK(mbsrtowcs(wide + 2, &input, 1, &state) == 1 && input && !*input);
    CHECK(mbsrtowcs(wide + 3, &input, 1, &state) == 0 && !input && !wcscmp(wide, L"abc"));
    const wchar_t* source = wide;
    CHECK(wcsrtombs(NULL, &source, 0, &state) == 3 && source == wide);
    CHECK(wcsrtombs(bytes, &source, 2, &state) == 2 && source == wide + 2);
    CHECK(wcsrtombs(bytes + 2, &source, 14, &state) == 1 && !source && !strcmp(bytes, "abc"));
    input = "a\200b";
    CHECK(mbsrtowcs(wide, &input, 16, &state) == (size_t)-1 && *input == '\200' && wide[0] == L'a');
    wchar_t invalid[] = {L'a', 0x100, L'b', 0};
    source = invalid;
    CHECK(wcsrtombs(bytes, &source, 16, &state) == (size_t)-1 && source == invalid + 1 &&
          bytes[0] == 'a');
    CHECK(wcscpy(wide, L"ab") == wide && wcscat(wide, L"cd") == wide && !wcscmp(wide, L"abcd"));
    CHECK(wcsncmp(wide, L"abcZ", 3) == 0 && wcsncmp(wide, L"abcZ", 4) > 0);
    CHECK(wcschr(wide, L'b') == wide + 1 && wcschr(wide, 0) == wide + 4 && !wcschr(wide, L'z'));
    CHECK(wcsstr(wide, L"bc") == wide + 1 && wcsstr(wide, L"") == wide && !wcsstr(wide, L"abcdef"));
    CHECK(wmemmove(wide + 1, wide, 5) == wide + 1 && !wcscmp(wide, L"aabcd"));
    CHECK(wcsncpy(wide, L"x", 4) == wide && wide[0] == L'x' && !wide[1] && !wide[3]);
    CHECK(wcsncat(wide, L"abc", 2) == wide && !wcscmp(wide, L"xab"));
    CHECK(wcsxfrm(NULL, wide, 0) == 3 && wcscoll(L"a", L"b") < 0);
    CHECK(wcswidth(L"abc", 10) == 3 && wcwidth(0) == 0 && wcwidth(L'\n') == -1);
    CHECK(wcswidth(L"a\n", 10) == -1 && wcwidth(0x100) == -1);
    CHECK(isnan(NAN) && isinf(INFINITY) && !isfinite(INFINITY) && signbit(-0.0));
    CHECK(fpclassify(0.0) == FP_ZERO && fpclassify(1.0) == FP_NORMAL && isunordered(NAN, 0.0));
    CHECK(iswalpha(L'A') && iswdigit(L'7') && iswspace(L'\n') && iswblank(L'\t'));
    CHECK(iswcntrl(127) && iswpunct(L'!') && !iswprint(127) && iswxdigit(L'f'));
    CHECK(!iswalpha(WEOF) && !iswprint(0x100) && !iswalnum(128));
    CHECK(towlower(L'A') == L'a' && towupper(L'b') == L'B' && towupper(WEOF) == WEOF);
    CHECK(iswctype(L'Z', wctype("upper")) && !iswctype(L'Z', wctype("lower")));
    CHECK(!wctype("unknown") && !wctrans("unknown") && !iswctype(L'a', 0));
    CHECK(towctrans(L'a', wctrans("toupper")) == L'A' &&
          towctrans(0x100, wctrans("tolower")) == 0x100);
    CHECK(iswalpha_l(0xe9, (locale_t)&utf8_locale) && !iswalpha_l(0xe9, (locale_t)&plain_locale));
    CHECK(towupper_l(0xe9, (locale_t)&utf8_locale) == 0xc9 && !iswalpha(0xe9));
    encoding_width = 4;
    CHECK(iswalpha(0xe9) && iswlower(0xe9) && towupper(0xe9) == 0xc9);
    CHECK(iswupper(0x10400) && towlower(0x10400) == 0x10428);
    CHECK(iswblank(0x2003) && iswspace(0x2003) && !iswgraph(0x2003));
    CHECK(wcwidth(0x301) == 0 && wcwidth(0x4e2d) == 2 && wcwidth(0x200d) == 0);
    CHECK(wcwidth(0x10ffff) == -1 && !iswprint(WEOF));
    CHECK(mbrtowc(&w, "\360\237", 2, &state) == (size_t)-2 && !mbsinit(&state));
    CHECK(mbrtowc(&w, "\230\200", 2, &state) == 2 && w == 0x1f600 && mbsinit(&state));
    CHECK(wcrtomb(bytes, w, &state) == 4 && !memcmp(bytes, "\360\237\230\200", 4));
    CHECK(mbrtowc(&w, "\355\240", 2, &state) == (size_t)-1 && mbsinit(&state));
    CHECK(mbrtowc(&w, "\364\220", 2, &state) == (size_t)-1 && mbsinit(&state));
    CHECK(mbrtowc(&w, "\340\237", 2, &state) == (size_t)-1 && mbsinit(&state));
    CHECK(wcrtomb(bytes, 0xd800, &state) == (size_t)-1);
    input = "a\303\251\360\237\230\200";
    CHECK(mbsrtowcs(wide, &input, 16, &state) == 3 && !input);
    source = wide;
    CHECK(wcsrtombs(bytes, &source, 6, &state) == 3 && source == wide + 2);
    CHECK(wcsrtombs(bytes + 3, &source, 5, &state) == 4 && !source);
    CHECK(!strcmp(bytes, "a\303\251\360\237\230\200"));
    for (unsigned code = 0; code <= 0x10ffff; ++code) {
        if (code >= 0xd800 && code <= 0xdfff)
            continue;
        const size_t length = wcrtomb(bytes, (wchar_t)code, &state);
        CHECK(length >= 1 && length <= 4);
        CHECK(mbrtowc(&w, bytes, length, &state) == (code ? length : 0) && w == (wchar_t)code &&
              mbsinit(&state));
    }
    return 0;
}

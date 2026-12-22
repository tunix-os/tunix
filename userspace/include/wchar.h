// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <locale.h>

typedef __WINT_TYPE__ wint_t;

/** Opaque restart state. Zero initialization selects the initial state. */
typedef struct {
    uint32_t __state;
} mbstate_t;

#define WEOF ((wint_t) - 1)
#define WCHAR_MIN __WCHAR_MIN__
#define WCHAR_MAX __WCHAR_MAX__

#ifdef __cplusplus
extern "C" {
#endif
int mbsinit(const mbstate_t*);
/** Restartable conversion for the active C or C.UTF-8 locale. Invalid
 * sequences report EILSEQ. An incomplete character returns (size_t)-2. */
size_t mbrlen(const char*, size_t, mbstate_t*);
size_t mbrtowc(wchar_t*, const char*, size_t, mbstate_t*);
size_t wcrtomb(char*, wchar_t, mbstate_t*);
/** NULL output measures without advancing the input pointer or state.
 * Otherwise limits count output elements, and a copied terminator sets the
 * input pointer to NULL. */
size_t mbsrtowcs(wchar_t*, const char**, size_t, mbstate_t*);
size_t wcsrtombs(char*, const wchar_t**, size_t, mbstate_t*);
wint_t btowc(int);
int wctob(wint_t);
int fwide(FILE*, int);
wint_t fgetwc(FILE*);
wint_t getwc(FILE*);
wint_t getwchar(void);
wint_t fputwc(wchar_t, FILE*);
wint_t putwc(wchar_t, FILE*);
wint_t putwchar(wchar_t);
wchar_t* fgetws(wchar_t*, int, FILE*);
int fputws(const wchar_t*, FILE*);
wint_t ungetwc(wint_t, FILE*);
int fwprintf(FILE*, const wchar_t*, ...);
int vfwprintf(FILE*, const wchar_t*, va_list);
int wprintf(const wchar_t*, ...);
int vwprintf(const wchar_t*, va_list);
int swprintf(wchar_t*, size_t, const wchar_t*, ...);
int vswprintf(wchar_t*, size_t, const wchar_t*, va_list);
int fwscanf(FILE*, const wchar_t*, ...);
int vfwscanf(FILE*, const wchar_t*, va_list);
int wscanf(const wchar_t*, ...);
int vwscanf(const wchar_t*, va_list);
int swscanf(const wchar_t*, const wchar_t*, ...);
int vswscanf(const wchar_t*, const wchar_t*, va_list);
FILE* open_wmemstream(wchar_t**, size_t*);
size_t wcslen(const wchar_t*);
size_t wcsnlen(const wchar_t*, size_t);
wchar_t* wcscpy(wchar_t*, const wchar_t*);
wchar_t* wcsncpy(wchar_t*, const wchar_t*, size_t);
wchar_t* wcscat(wchar_t*, const wchar_t*);
wchar_t* wcsncat(wchar_t*, const wchar_t*, size_t);
int wcscmp(const wchar_t*, const wchar_t*);
int wcsncmp(const wchar_t*, const wchar_t*, size_t);
wchar_t* wcschr(const wchar_t*, wchar_t);
wchar_t* wcsrchr(const wchar_t*, wchar_t);
wchar_t* wcsstr(const wchar_t*, const wchar_t*);
int wcscoll(const wchar_t*, const wchar_t*);
size_t wcsxfrm(wchar_t*, const wchar_t*, size_t);
int wcscoll_l(const wchar_t*, const wchar_t*, locale_t);
size_t wcsxfrm_l(wchar_t*, const wchar_t*, size_t, locale_t);
wchar_t* wmemcpy(wchar_t*, const wchar_t*, size_t);
wchar_t* wmemmove(wchar_t*, const wchar_t*, size_t);
wchar_t* wmemset(wchar_t*, wchar_t, size_t);
int wmemcmp(const wchar_t*, const wchar_t*, size_t);
wchar_t* wmemchr(const wchar_t*, wchar_t, size_t);
/** C-locale display width: NUL is zero, printable ASCII one, other values -1. */
int wcwidth(wchar_t);
int wcswidth(const wchar_t*, size_t);
#ifdef __cplusplus
}
#endif

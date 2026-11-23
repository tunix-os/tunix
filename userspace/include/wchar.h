#pragma once
#include <stddef.h>
#include <stdint.h>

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

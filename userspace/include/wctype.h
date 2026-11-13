#pragma once
#include <wchar.h>

typedef unsigned long wctype_t;
typedef unsigned long wctrans_t;

#ifdef __cplusplus
extern "C" {
#endif
/** C/POSIX ASCII classification. Non-ASCII values, including WEOF, are false.
 * Property/transform tokens describe libc operations, not locale authority. */
int iswalnum(wint_t);
int iswalpha(wint_t);
int iswblank(wint_t);
int iswcntrl(wint_t);
int iswdigit(wint_t);
int iswgraph(wint_t);
int iswlower(wint_t);
int iswprint(wint_t);
int iswpunct(wint_t);
int iswspace(wint_t);
int iswupper(wint_t);
int iswxdigit(wint_t);
wctype_t wctype(const char*);
int iswctype(wint_t, wctype_t);
/** Case conversion leaves values outside ASCII unchanged. Unknown names
 * return token zero; callers must obtain a valid token before applying it. */
wint_t towlower(wint_t);
wint_t towupper(wint_t);
wctrans_t wctrans(const char*);
wint_t towctrans(wint_t, wctrans_t);
#ifdef __cplusplus
}
#endif

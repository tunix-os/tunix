#pragma once
#include <ctype.h>
#include <stddef.h>
#include <string.h>
/* Tunix currently exposes only C/POSIX byte locales. Keep the upstream matcher
 * algorithm, with private single-byte decoding and ASCII character classes. */
#define mbtowc __tunix_pattern_mbtowc
static inline int mbtowc(wchar_t* output, const char* input, size_t size) {
    if (!input) return 0;
    if (!size) { *output = 0; return -1; }
    *output = (unsigned char)*input;
    return *input != 0;
}
static inline int towupper(int c) { return c >= 0 && c < 128 ? toupper(c) : c; }
static inline int towlower(int c) { return c >= 0 && c < 128 ? tolower(c) : c; }
static inline unsigned wctype(const char* name) {
    static const char* const names[] = {"alnum", "alpha", "blank", "cntrl", "digit", "graph",
        "lower", "print", "punct", "space", "upper", "xdigit"};
    for (unsigned i = 0; i < sizeof(names)/sizeof(names[0]); ++i)
        if (!strcmp(name, names[i])) return i + 1;
    return 0;
}
static inline int iswctype(int c, unsigned type) {
    if (c < 0 || c > 127) return 0;
    switch (type) {
    case 1: return isalnum(c); case 2: return isalpha(c); case 3: return isblank(c);
    case 4: return iscntrl(c); case 5: return isdigit(c); case 6: return isgraph(c);
    case 7: return islower(c); case 8: return isprint(c); case 9: return ispunct(c);
    case 10: return isspace(c); case 11: return isupper(c); case 12: return isxdigit(c);
    default: return 0;
    }
}

#define hidden __attribute__((visibility("hidden")))
#define LCTRANS_CUR(message) (message)
typedef unsigned wint_t;
typedef unsigned wctype_t;
static inline size_t wcslen(const wchar_t* text) {
    size_t length = 0;
    while (text[length]) ++length;
    return length;
}
#define iswalnum(c) iswctype((c), 1)
#define iswalpha(c) iswctype((c), 2)
#define iswblank(c) iswctype((c), 3)
#define iswcntrl(c) iswctype((c), 4)
#define iswdigit(c) iswctype((c), 5)
#define iswgraph(c) iswctype((c), 6)
#define iswlower(c) iswctype((c), 7)
#define iswprint(c) iswctype((c), 8)
#define iswpunct(c) iswctype((c), 9)
#define iswspace(c) iswctype((c), 10)
#define iswupper(c) iswctype((c), 11)
#define iswxdigit(c) iswctype((c), 12)

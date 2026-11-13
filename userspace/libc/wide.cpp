/* Native C/POSIX single-byte conversion. Unicode locale selection is not
 * implemented: reject invalid bytes rather than silently treating them as UTF-8. */
#include <wchar.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <wctype.h>
#include <ctype.h>

extern "C" {
int mbsinit(const mbstate_t* state) {
    return !state || !state->__state;
}

size_t mbrtowc(wchar_t* out, const char* text, size_t bytes, mbstate_t*) {
    if (!text)
        return 0;
    if (!bytes)
        return size_t(-2);
    const auto value = static_cast<unsigned char>(*text);
    if (value > 127) {
        errno = EILSEQ;
        return size_t(-1);
    }
    if (out)
        *out = value;
    return value != 0;
}

size_t mbrlen(const char* text, size_t bytes, mbstate_t* state) {
    return mbrtowc(nullptr, text, bytes, state);
}

size_t wcrtomb(char* out, wchar_t value, mbstate_t*) {
    if (!out)
        return 1;
    if (static_cast<unsigned>(value) > 127) {
        errno = EILSEQ;
        return size_t(-1);
    }
    *out = char(value);
    return 1;
}

size_t mbsrtowcs(wchar_t* out, const char** source, size_t limit, mbstate_t* state) {
    const char* text = *source;
    size_t done = 0;
    while (!out || done < limit) {
        wchar_t value = 0;
        const auto result = mbrtowc(&value, text, 1, state);
        if (result == size_t(-1)) {
            if (out)
                *source = text;
            return result;
        }
        if (out)
            out[done] = value;
        if (!value) {
            if (out)
                *source = nullptr;
            return done;
        }
        ++done;
        ++text;
    }
    *source = text;
    return done;
}

size_t wcsrtombs(char* out, const wchar_t** source, size_t limit, mbstate_t* state) {
    const wchar_t* text = *source;
    size_t done = 0;
    while (!out || done < limit) {
        char value = 0;
        const auto result = wcrtomb(&value, *text, state);
        if (result == size_t(-1)) {
            if (out)
                *source = text;
            return result;
        }
        if (out)
            out[done] = value;
        if (!value) {
            if (out)
                *source = nullptr;
            return done;
        }
        ++done;
        ++text;
    }
    *source = text;
    return done;
}

int mbtowc(wchar_t* out, const char* text, size_t bytes) {
    const auto result = mbrtowc(out, text, bytes, nullptr);
    return result == size_t(-2) ? -1 : int(result);
}

int mblen(const char* text, size_t bytes) {
    return mbtowc(nullptr, text, bytes);
}

int wctomb(char* out, wchar_t value) {
    return out ? int(wcrtomb(out, value, nullptr)) : 0;
}

size_t mbstowcs(wchar_t* out, const char* text, size_t limit) {
    return mbsrtowcs(out, &text, limit, nullptr);
}

size_t wcstombs(char* out, const wchar_t* text, size_t limit) {
    return wcsrtombs(out, &text, limit, nullptr);
}

wint_t btowc(int value) {
    return unsigned(value) < 128 ? wint_t(value) : WEOF;
}

int wctob(wint_t value) {
    return value < 128 ? int(value) : -1;
}

size_t wcslen(const wchar_t* text) {
    size_t n = 0;
    while (text[n])
        ++n;
    return n;
}

size_t wcsnlen(const wchar_t* text, size_t limit) {
    size_t n = 0;
    while (n < limit && text[n])
        ++n;
    return n;
}

wchar_t* wmemcpy(wchar_t* out, const wchar_t* in, size_t n) {
    return static_cast<wchar_t*>(memcpy(out, in, n * sizeof(wchar_t)));
}

wchar_t* wmemmove(wchar_t* out, const wchar_t* in, size_t n) {
    return static_cast<wchar_t*>(memmove(out, in, n * sizeof(wchar_t)));
}

wchar_t* wmemset(wchar_t* out, wchar_t value, size_t n) {
    for (size_t i = 0; i < n; ++i)
        out[i] = value;
    return out;
}

int wmemcmp(const wchar_t* a, const wchar_t* b, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
    return 0;
}

wchar_t* wmemchr(const wchar_t* text, wchar_t value, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (text[i] == value)
            return const_cast<wchar_t*>(text + i);
    return nullptr;
}

wchar_t* wcscpy(wchar_t* out, const wchar_t* text) {
    return wmemcpy(out, text, wcslen(text) + 1);
}

wchar_t* wcsncpy(wchar_t* out, const wchar_t* text, size_t n) {
    const auto len = wcsnlen(text, n);
    wmemcpy(out, text, len);
    wmemset(out + len, 0, n - len);
    return out;
}

wchar_t* wcscat(wchar_t* out, const wchar_t* text) {
    wcscpy(out + wcslen(out), text);
    return out;
}

wchar_t* wcsncat(wchar_t* out, const wchar_t* text, size_t n) {
    auto* end = out + wcslen(out);
    const auto len = wcsnlen(text, n);
    wmemcpy(end, text, len);
    end[len] = 0;
    return out;
}

int wcsncmp(const wchar_t* a, const wchar_t* b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
        if (!a[i])
            break;
    }
    return 0;
}

int wcscmp(const wchar_t* a, const wchar_t* b) {
    return wcsncmp(a, b, SIZE_MAX);
}

wchar_t* wcschr(const wchar_t* text, wchar_t value) {
    do {
        if (*text == value)
            return const_cast<wchar_t*>(text);
    } while (*text++);
    return nullptr;
}

wchar_t* wcsrchr(const wchar_t* text, wchar_t value) {
    const wchar_t* found = nullptr;
    do {
        if (*text == value)
            found = text;
    } while (*text++);
    return const_cast<wchar_t*>(found);
}

wchar_t* wcsstr(const wchar_t* text, const wchar_t* needle) {
    const auto n = wcslen(needle);
    if (!n)
        return const_cast<wchar_t*>(text);
    for (; *text; ++text)
        if (!wcsncmp(text, needle, n))
            return const_cast<wchar_t*>(text);
    return nullptr;
}

int wcscoll(const wchar_t* a, const wchar_t* b) {
    return wcscmp(a, b);
}

size_t wcsxfrm(wchar_t* out, const wchar_t* text, size_t n) {
    const auto len = wcslen(text);
    if (n)
        wmemcpy(out, text, n > len ? len + 1 : n);
    return len;
}

int wcwidth(wchar_t c) {
    return !c ? 0 : unsigned(c) - 32 < 95 ? 1 : -1;
}

int wcswidth(const wchar_t* text, size_t n) {
    int width = 0;
    for (size_t i = 0; i < n && text[i]; ++i) {
        const auto step = wcwidth(text[i]);
        if (step < 0)
            return -1;
        if (width == INT_MAX) {
            errno = EOVERFLOW;
            return -1;
        }
        width += step;
    }
    return width;
}

// Classify only values representable in the C locale. This check also keeps
// WEOF and arbitrary wide scalars out of the narrow ctype domain.
#define WIDE_CLASS(name) int isw##name(wint_t c) { return c < 128 && is##name(int(c)); }
WIDE_CLASS(alnum)
WIDE_CLASS(alpha)
WIDE_CLASS(blank)
WIDE_CLASS(cntrl)
WIDE_CLASS(digit)
WIDE_CLASS(graph)
WIDE_CLASS(lower)
WIDE_CLASS(print)
WIDE_CLASS(punct)
WIDE_CLASS(space)
WIDE_CLASS(upper)
WIDE_CLASS(xdigit)
#undef WIDE_CLASS

wctype_t wctype(const char* name) {
    constexpr const char* names[] = {"alnum", "alpha", "blank", "cntrl", "digit", "graph",
                                    "lower", "print", "punct", "space", "upper", "xdigit"};
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); ++i)
        if (!strcmp(name, names[i]))
            return i + 1;
    return 0;
}

int iswctype(wint_t c, wctype_t property) {
    constexpr int (*classes[])(wint_t) = {iswalnum, iswalpha, iswblank, iswcntrl, iswdigit,
                                        iswgraph, iswlower, iswprint, iswpunct, iswspace,
                                        iswupper, iswxdigit};
    return property && property <= sizeof(classes) / sizeof(*classes)
               ? classes[property - 1](c) : 0;
}

wint_t towlower(wint_t c) { return c < 128 ? wint_t(tolower(int(c))) : c; }
wint_t towupper(wint_t c) { return c < 128 ? wint_t(toupper(int(c))) : c; }

wctrans_t wctrans(const char* name) {
    return !strcmp(name, "tolower") ? 1 : !strcmp(name, "toupper") ? 2 : 0;
}

wint_t towctrans(wint_t c, wctrans_t transform) {
    return transform == 1 ? towlower(c) : transform == 2 ? towupper(c) : c;
}
}

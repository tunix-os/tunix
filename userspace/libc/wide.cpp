#include <wchar.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <wctype.h>
#include <ctype.h>
#include "wide_internal.hpp"
#include "wide_encode.h"

extern "C" bool __tunix_locale_utf8(locale_t);

namespace {
enum Property : unsigned {
    alphabetic = 1, uppercase = 2, lowercase = 4, space = 8, blank = 16,
    control = 32, printable = 64, zero_width = 128, double_width = 256
};
struct PropertyRange { unsigned first, last, flags; };
struct CaseMapping { unsigned from, to; };
#include "unicode_ctype_data.inc"

unsigned unicode_properties(unsigned scalar, bool utf8) {
    if (scalar > 0x10ffff || !utf8)
        return 0;
    size_t first = 0, end = sizeof(properties) / sizeof(*properties);
    while (first < end) {
        const auto middle = first + (end - first) / 2;
        const auto& range = properties[middle];
        if (scalar < range.first)
            end = middle;
        else if (scalar > range.last)
            first = middle + 1;
        else
            return range.flags;
    }
    return 0;
}

template <size_t Count> wint_t unicode_case(wint_t c, const CaseMapping (&table)[Count], bool utf8) {
    if (c > 0x10ffff || !utf8)
        return c;
    size_t first = 0, end = Count;
    while (first < end) {
        const auto middle = first + (end - first) / 2;
        if (table[middle].from < c)
            first = middle + 1;
        else
            end = middle;
    }
    return first < Count && table[first].from == c ? table[first].to : c;
}

// The decoder holds up to 21 scalar bits plus lead length and continuations
// remaining. Its state is private to the caller or to the current libc thread.
size_t invalid(mbstate_t& state) {
    state = {};
    errno = EILSEQ;
    return size_t(-1);
}
}

namespace tunix::wide {
size_t decode(wchar_t* out, const char* text, size_t bytes, mbstate_t& state, bool utf8) {
    if (!bytes)
        return size_t(-2);
    unsigned value = state.__state & 0x1fffff;
    unsigned remaining = (state.__state >> 24) & 3;
    unsigned length = state.__state >> 26;
    size_t used = 0;
    if (!remaining) {
        const auto lead = static_cast<unsigned char>(text[used++]);
        if (lead < 0x80) {
            if (out)
                *out = lead;
            return lead != 0;
        }
        if (!utf8 || lead < 0xc2 || lead > 0xf4)
            return invalid(state);
        length = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
        remaining = length - 1;
        value = lead & (0x7f >> length);
    }
    if (!utf8)
        return invalid(state);
    while (remaining && used < bytes) {
        const auto c = static_cast<unsigned char>(text[used++]);
        if (c < 0x80 || c > 0xbf)
            return invalid(state);
        if (remaining == length - 1 &&
            ((length == 3 && ((value == 0 && c < 0xa0) || (value == 13 && c >= 0xa0))) ||
             (length == 4 && ((value == 0 && c < 0x90) || (value == 4 && c >= 0x90)))))
            return invalid(state);
        value = (value << 6) | (c & 63);
        --remaining;
    }
    if (remaining) {
        state.__state = value | (remaining << 24) | (length << 26);
        return size_t(-2);
    }
    state = {};
    if (out)
        *out = wchar_t(value);
    return used;
}

size_t encode(char* out, unsigned value, bool utf8) {
    return size_t(tunix_encode_scalar(out, value, utf8));
}
}

using tunix::wide::decode;
using tunix::wide::encode;

extern "C" {
int mbsinit(const mbstate_t* state) {
    return !state || !state->__state;
}

size_t mbrtowc(wchar_t* out, const char* text, size_t bytes, mbstate_t* state) {
    static thread_local mbstate_t implicit;
    auto& active = state ? *state : implicit;
    if (!text)
        return decode(nullptr, "", 1, active, MB_CUR_MAX == 4);
    return decode(out, text, bytes, active, MB_CUR_MAX == 4);
}

size_t mbrlen(const char* text, size_t bytes, mbstate_t* state) {
    static thread_local mbstate_t implicit;
    return mbrtowc(nullptr, text, bytes, state ? state : &implicit);
}

size_t wcrtomb(char* out, wchar_t value, mbstate_t* state) {
    if (!out) {
        if (state)
            *state = {};
        return 1;
    }
    return encode(out, unsigned(value), MB_CUR_MAX == 4);
}

size_t mbsrtowcs(wchar_t* out, const char** source, size_t limit, mbstate_t* state) {
    static thread_local mbstate_t implicit;
    auto& active = state ? *state : implicit;
    auto measured = active;
    auto& cursor = out ? active : measured;
    const bool utf8 = MB_CUR_MAX == 4;
    const char* text = *source;
    size_t done = 0;
    while (!out || done < limit) {
        wchar_t value = 0;
        const auto result = decode(&value, text, 4, cursor, utf8);
        if (result == size_t(-1)) {
            if (out)
                *source = text;
            return result;
        }
        if (out)
            out[done] = value;
        if (!result) {
            if (out)
                *source = nullptr;
            return done;
        }
        ++done;
        text += result;
    }
    *source = text;
    return done;
}

size_t wcsrtombs(char* out, const wchar_t** source, size_t limit, mbstate_t*) {
    const bool utf8 = MB_CUR_MAX == 4;
    const wchar_t* text = *source;
    size_t done = 0;
    while (!out || done < limit) {
        char encoded[4];
        const auto result = encode(encoded, unsigned(*text), utf8);
        if (result == size_t(-1)) {
            if (out)
                *source = text;
            return result;
        }
        if (out && result > limit - done)
            break;
        if (out)
            memcpy(out + done, encoded, result);
        if (!*text) {
            if (out)
                *source = nullptr;
            return done;
        }
        done += result;
        ++text;
    }
    *source = text;
    return done;
}

int mbtowc(wchar_t* out, const char* text, size_t bytes) {
    mbstate_t state{};
    const auto result = text ? mbrtowc(out, text, bytes, &state) : 0;
    return result == size_t(-2) ? -1 : int(result);
}

int mblen(const char* text, size_t bytes) {
    return mbtowc(nullptr, text, bytes);
}

int wctomb(char* out, wchar_t value) {
    return out ? int(wcrtomb(out, value, nullptr)) : 0;
}

size_t mbstowcs(wchar_t* out, const char* text, size_t limit) {
    mbstate_t state{};
    return mbsrtowcs(out, &text, limit, &state);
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

int wcscoll_l(const wchar_t* left, const wchar_t* right, locale_t) {
    return wcscoll(left, right);
}

size_t wcsxfrm_l(wchar_t* output, const wchar_t* input, size_t capacity, locale_t) {
    return wcsxfrm(output, input, capacity);
}

int wcwidth(wchar_t c) {
    if (unsigned(c) < 128)
        return !c ? 0 : unsigned(c) - 32 < 95 ? 1 : -1;
    const auto flags = unicode_properties(unsigned(c), MB_CUR_MAX == 4);
    if (!(flags & printable))
        return -1;
    if (flags & zero_width)
        return 0;
    return flags & double_width ? 2 : 1;
}

int wcswidth(const wchar_t* text, size_t n) {
    int width = 0;
    for (size_t i = 0; i < n && text[i]; ++i) {
        const auto step = wcwidth(text[i]);
        if (step < 0)
            return -1;
        if (step > INT_MAX - width) {
            errno = EOVERFLOW;
            return -1;
        }
        width += step;
    }
    return width;
}

#define WIDE_CLASS(name, flags)                                                     \
    int isw##name(wint_t c) {                                                       \
        return c < 128 ? is##name(int(c))                                           \
                       : bool(unicode_properties(c, MB_CUR_MAX == 4) & (flags));   \
    }                                                                              \
    int isw##name##_l(wint_t c, locale_t locale) {                                   \
        return c < 128 ? is##name(int(c))                                           \
                       : bool(unicode_properties(c, __tunix_locale_utf8(locale)) & (flags)); \
    }
WIDE_CLASS(alnum, alphabetic)
WIDE_CLASS(alpha, alphabetic)
WIDE_CLASS(blank, blank)
WIDE_CLASS(cntrl, control)
WIDE_CLASS(digit, 0)
WIDE_CLASS(lower, lowercase)
WIDE_CLASS(print, printable)
WIDE_CLASS(space, space)
WIDE_CLASS(upper, uppercase)
WIDE_CLASS(xdigit, 0)
#undef WIDE_CLASS

int iswgraph(wint_t c) {
    if (c < 128)
        return isgraph(int(c));
    const auto flags = unicode_properties(c, MB_CUR_MAX == 4);
    return (flags & printable) && !(flags & space);
}

int iswpunct(wint_t c) {
    if (c < 128)
        return ispunct(int(c));
    const auto flags = unicode_properties(c, MB_CUR_MAX == 4);
    return (flags & printable) && !(flags & (space | alphabetic));
}

int iswgraph_l(wint_t c, locale_t locale) {
    if (c < 128)
        return isgraph(int(c));
    const auto flags = unicode_properties(c, __tunix_locale_utf8(locale));
    return (flags & printable) && !(flags & space);
}

int iswpunct_l(wint_t c, locale_t locale) {
    if (c < 128)
        return ispunct(int(c));
    const auto flags = unicode_properties(c, __tunix_locale_utf8(locale));
    return (flags & printable) && !(flags & (space | alphabetic));
}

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

wctype_t wctype_l(const char* name, locale_t) {
    return wctype(name);
}

int iswctype_l(wint_t c, wctype_t property, locale_t locale) {
    constexpr int (*classes[])(wint_t, locale_t) = {
        iswalnum_l, iswalpha_l, iswblank_l, iswcntrl_l, iswdigit_l, iswgraph_l,
        iswlower_l, iswprint_l, iswpunct_l, iswspace_l, iswupper_l, iswxdigit_l};
    return property && property <= sizeof(classes) / sizeof(*classes)
               ? classes[property - 1](c, locale) : 0;
}

wint_t towlower(wint_t c) {
    return c < 128 ? wint_t(tolower(int(c))) : unicode_case(c, lower_cases, MB_CUR_MAX == 4);
}

wint_t towupper(wint_t c) {
    return c < 128 ? wint_t(toupper(int(c))) : unicode_case(c, upper_cases, MB_CUR_MAX == 4);
}

wint_t towlower_l(wint_t c, locale_t locale) {
    return c < 128 ? wint_t(tolower(int(c)))
                   : unicode_case(c, lower_cases, __tunix_locale_utf8(locale));
}

wint_t towupper_l(wint_t c, locale_t locale) {
    return c < 128 ? wint_t(toupper(int(c)))
                   : unicode_case(c, upper_cases, __tunix_locale_utf8(locale));
}

wctrans_t wctrans(const char* name) {
    return !strcmp(name, "tolower") ? 1 : !strcmp(name, "toupper") ? 2 : 0;
}

wint_t towctrans(wint_t c, wctrans_t transform) {
    return transform == 1 ? towlower(c) : transform == 2 ? towupper(c) : c;
}

wctrans_t wctrans_l(const char* name, locale_t) {
    return wctrans(name);
}

wint_t towctrans_l(wint_t c, wctrans_t transform, locale_t locale) {
    return transform == 1 ? towlower_l(c, locale) : transform == 2 ? towupper_l(c, locale) : c;
}
}

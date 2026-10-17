#include <locale.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <limits.h>

namespace {
char current[] = "C", decimal[] = ".", empty[] = "";

constexpr lconv c_conventions() {
    lconv value{};
    value.decimal_point = decimal;
    value.thousands_sep = value.grouping = value.int_curr_symbol = value.currency_symbol = empty;
    value.mon_decimal_point = value.mon_thousands_sep = value.mon_grouping = empty;
    value.positive_sign = value.negative_sign = empty;
    value.int_frac_digits = value.frac_digits = CHAR_MAX;
    value.p_cs_precedes = value.p_sep_by_space = value.n_cs_precedes = value.n_sep_by_space =
        CHAR_MAX;
    value.p_sign_posn = value.n_sign_posn = CHAR_MAX;
    value.int_p_cs_precedes = value.int_p_sep_by_space = CHAR_MAX;
    value.int_n_cs_precedes = value.int_n_sep_by_space = CHAR_MAX;
    value.int_p_sign_posn = value.int_n_sign_posn = CHAR_MAX;
    return value;
}

constinit lconv conventions = c_conventions();

bool supported(const char* name) {
    return !strcmp(name, "C") || !strcmp(name, "POSIX");
}

unsigned fold(unsigned char c) {
    return unsigned(c) - 'A' < 26 ? c | 32 : c;
}
}

extern "C" {
bool __tunix_c_locale_environment(int);

char* setlocale(int category, const char* name) {
    if (category < LC_CTYPE || category > LC_ALL) {
        errno = EINVAL;
        return nullptr;
    }
    if (!name) {
        return current;
    }
    if (!*name) {
        if (!__tunix_c_locale_environment(category)) {
            errno = ENOENT;
            return nullptr;
        }
        return current;
    }
    if (!supported(name)) {
        errno = ENOENT;
        return nullptr;
    }
    return current;
}

struct lconv* localeconv() {
    return &conventions;
}

int strcoll(const char* left, const char* right) {
    return strcmp(left, right);
}

size_t strxfrm(char* output, const char* input, size_t capacity) {
    const size_t length = strlen(input);
    if (capacity) {
        memcpy(output, input, capacity > length ? length + 1 : capacity);
    }
    return length;
}

int strncasecmp(const char* left, const char* right, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const unsigned a = fold(left[i]), b = fold(right[i]);
        if (a != b || !a) {
            return int(a) - int(b);
        }
    }
    return 0;
}

int strcasecmp(const char* left, const char* right) {
    return strncasecmp(left, right, SIZE_MAX);
}
}

#include <locale.h>
#include <langinfo.h>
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

char* nl_langinfo(nl_item item) {
    // setlocale admits only C and its POSIX alias, so callers can borrow the
    // process-lifetime catalog without locking or allocating strings.
    static constexpr const char* values[] = {
        "US-ASCII", // CODESET
        "%a %b %e %H:%M:%S %Y", // D_T_FMT
        "%m/%d/%y", // D_FMT
        "%H:%M:%S", // T_FMT
        "%I:%M:%S %p", // T_FMT_AMPM
        "AM", // AM_STR
        "PM", // PM_STR
        "Sunday", // DAY_1
        "Monday", // DAY_2
        "Tuesday", // DAY_3
        "Wednesday", // DAY_4
        "Thursday", // DAY_5
        "Friday", // DAY_6
        "Saturday", // DAY_7
        "Sun", // ABDAY_1
        "Mon", // ABDAY_2
        "Tue", // ABDAY_3
        "Wed", // ABDAY_4
        "Thu", // ABDAY_5
        "Fri", // ABDAY_6
        "Sat", // ABDAY_7
        "January", // MON_1
        "February", // MON_2
        "March", // MON_3
        "April", // MON_4
        "May", // MON_5
        "June", // MON_6
        "July", // MON_7
        "August", // MON_8
        "September", // MON_9
        "October", // MON_10
        "November", // MON_11
        "December", // MON_12
        "Jan", // ABMON_1
        "Feb", // ABMON_2
        "Mar", // ABMON_3
        "Apr", // ABMON_4
        "May", // ABMON_5
        "Jun", // ABMON_6
        "Jul", // ABMON_7
        "Aug", // ABMON_8
        "Sep", // ABMON_9
        "Oct", // ABMON_10
        "Nov", // ABMON_11
        "Dec", // ABMON_12
        "", // ERA
        "", // ERA_D_FMT
        "", // ERA_D_T_FMT
        "", // ERA_T_FMT
        "", // ALT_DIGITS
        ".", // RADIXCHAR
        "", // THOUSEP
        "^[yY]", // YESEXPR
        "^[nN]", // NOEXPR
        "-", // CRNCYSTR
    };
    static_assert(sizeof(values) / sizeof(*values) == CRNCYSTR + 1);
    return item >= 0 && item <= CRNCYSTR ? const_cast<char*>(values[item]) : empty;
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

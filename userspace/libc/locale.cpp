// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <locale.h>
#include <langinfo.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <limits.h>

struct tunix_locale {
    unsigned categories;
    char composite[sizeof("LC_CTYPE=C.UTF-8;LC_NUMERIC=C.UTF-8;LC_TIME=C.UTF-8;"
                          "LC_COLLATE=C.UTF-8;LC_MONETARY=C.UTF-8;LC_MESSAGES=C.UTF-8")];
};

namespace {
char c_name[] = "C", utf8_name[] = "C.UTF-8", decimal[] = ".", empty[] = "";
unsigned utf8_categories;
constexpr unsigned all_categories = LC_ALL_MASK;
constexpr const char* categories[] = {"LC_CTYPE",   "LC_NUMERIC",  "LC_TIME",
                                      "LC_COLLATE", "LC_MONETARY", "LC_MESSAGES"};

struct LocaleCatalog {
    tunix_locale variants[LC_ALL_MASK + 1]{};

    constexpr LocaleCatalog() {
        for (unsigned mask = 0; mask <= all_categories; ++mask) {
            auto& variant = variants[mask];
            variant.categories = mask;
            char* out = variant.composite;
            for (unsigned category = 0; category < LC_ALL; ++category) {
                for (auto* p = categories[category]; *p; ++p)
                    *out++ = *p;
                *out++ = '=';
                const char* encoding = (mask & (1u << category)) ? "C.UTF-8" : "C";
                while (*encoding)
                    *out++ = *encoding++;
                *out++ = category + 1 < LC_ALL ? ';' : '\0';
            }
        }
    }
};

constexpr LocaleCatalog catalog;
thread_local locale_t selected_locale; // nullptr selects the global locale.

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

int encoding(const char* name, size_t length) {
    if ((length == 1 && *name == 'C') || (length == 5 && !memcmp(name, "POSIX", 5)))
        return 0;
    if ((length == 7 && !memcmp(name, "C.UTF-8", 7)) || (length == 6 && !memcmp(name, "C.utf8", 6)))
        return 1;
    return -1;
}

int selection(int category, const char* name) {
    const int single = encoding(name, strlen(name));
    if (single >= 0)
        return single ? int(all_categories) : 0;
    if (category != LC_ALL)
        return -1;
    unsigned result = 0;
    for (unsigned i = 0; i < LC_ALL; ++i) {
        const auto length = strlen(categories[i]);
        if (strncmp(name, categories[i], length) || name[length] != '=')
            return -1;
        name += length + 1;
        const auto end = strchr(name, ';');
        if (bool(end) != (i + 1 < LC_ALL))
            return -1;
        const int mode = encoding(name, end ? size_t(end - name) : strlen(name));
        if (mode < 0)
            return -1;
        result |= unsigned(mode) << i;
        if (end)
            name = end + 1;
    }
    return int(result);
}

char* describe(int category, unsigned modes) {
    if (category != LC_ALL)
        return (modes & (1u << category)) ? utf8_name : c_name;
    if (!modes || modes == all_categories)
        return modes ? utf8_name : c_name;
    return const_cast<char*>(catalog.variants[modes].composite);
}

int modes_for(locale_t locale) {
    if (locale == LC_GLOBAL_LOCALE)
        return int(__atomic_load_n(&utf8_categories, __ATOMIC_RELAXED));
    const uintptr_t offset = uintptr_t(locale) - uintptr_t(catalog.variants);
    if (offset >= sizeof(catalog.variants) || offset % sizeof(tunix_locale))
        return -1;
    return int(catalog.variants[offset / sizeof(tunix_locale)].categories);
}

unsigned fold(unsigned char c) {
    return unsigned(c) - 'A' < 26 ? c | 32 : c;
}
}

extern "C" {
int __tunix_locale_environment(unsigned);

int __tunix_locale_encoding(const char* name) {
    return encoding(name, strlen(name));
}

size_t __tunix_mb_cur_max() {
    const auto modes = selected_locale ? selected_locale->categories
                                       : __atomic_load_n(&utf8_categories, __ATOMIC_RELAXED);
    return (modes & LC_CTYPE_MASK) ? 4 : 1;
}

bool __tunix_locale_utf8(locale_t locale) {
    const auto modes = modes_for(locale);
    return modes >= 0 && (modes & LC_CTYPE_MASK);
}

locale_t newlocale(int mask, const char* name, locale_t base) {
    const int inherited = base ? modes_for(base) : 0;
    if (!name || (unsigned(mask) & ~all_categories) || inherited < 0 || base == LC_GLOBAL_LOCALE) {
        errno = EINVAL;
        return nullptr;
    }
    const int modes = *name ? selection(LC_ALL, name) : __tunix_locale_environment(unsigned(mask));
    if (modes < 0) {
        errno = ENOENT;
        return nullptr;
    }
    return &catalog.variants[(inherited & ~mask) | (modes & mask)];
}

locale_t duplocale(locale_t locale) {
    const auto modes = modes_for(locale);
    if (modes < 0) {
        errno = EINVAL;
        return nullptr;
    }
    return &catalog.variants[modes];
}

void freelocale(locale_t) {
    // Objects refer to immutable combinations of the supported categories.
}

locale_t uselocale(locale_t locale) {
    const auto previous = selected_locale ? selected_locale : LC_GLOBAL_LOCALE;
    if (!locale)
        return previous;
    if (modes_for(locale) < 0) {
        errno = EINVAL;
        return nullptr;
    }
    selected_locale = locale == LC_GLOBAL_LOCALE ? nullptr : locale;
    return previous;
}

const char* getlocalename_l(int category, locale_t locale) {
    const int modes = modes_for(locale);
    if (category < LC_CTYPE || category > LC_ALL || modes < 0) {
        errno = EINVAL;
        return nullptr;
    }
    return describe(category, unsigned(modes));
}

char* setlocale(int category, const char* name) {
    if (category < LC_CTYPE || category > LC_ALL) {
        errno = EINVAL;
        return nullptr;
    }
    if (!name) {
        return describe(category, __atomic_load_n(&utf8_categories, __ATOMIC_RELAXED));
    }
    const unsigned mask = category == LC_ALL ? all_categories : 1u << category;
    const int modes = *name ? selection(category, name) : __tunix_locale_environment(mask);
    if (modes < 0) {
        errno = ENOENT;
        return nullptr;
    }
    auto old = __atomic_load_n(&utf8_categories, __ATOMIC_RELAXED);
    unsigned updated;
    do {
        updated = (old & ~mask) | (unsigned(modes) & mask);
    } while (!__atomic_compare_exchange_n(&utf8_categories, &old, updated, true, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
    return describe(category, updated);
}

static char* langinfo(nl_item item, bool utf8) {
    if (item == CODESET && utf8)
        return const_cast<char*>("UTF-8");
    static constexpr const char* values[] = {
        "US-ASCII",             // CODESET
        "%a %b %e %H:%M:%S %Y", // D_T_FMT
        "%m/%d/%y",             // D_FMT
        "%H:%M:%S",             // T_FMT
        "%I:%M:%S %p",          // T_FMT_AMPM
        "AM",                   // AM_STR
        "PM",                   // PM_STR
        "Sunday",               // DAY_1
        "Monday",               // DAY_2
        "Tuesday",              // DAY_3
        "Wednesday",            // DAY_4
        "Thursday",             // DAY_5
        "Friday",               // DAY_6
        "Saturday",             // DAY_7
        "Sun",                  // ABDAY_1
        "Mon",                  // ABDAY_2
        "Tue",                  // ABDAY_3
        "Wed",                  // ABDAY_4
        "Thu",                  // ABDAY_5
        "Fri",                  // ABDAY_6
        "Sat",                  // ABDAY_7
        "January",              // MON_1
        "February",             // MON_2
        "March",                // MON_3
        "April",                // MON_4
        "May",                  // MON_5
        "June",                 // MON_6
        "July",                 // MON_7
        "August",               // MON_8
        "September",            // MON_9
        "October",              // MON_10
        "November",             // MON_11
        "December",             // MON_12
        "Jan",                  // ABMON_1
        "Feb",                  // ABMON_2
        "Mar",                  // ABMON_3
        "Apr",                  // ABMON_4
        "May",                  // ABMON_5
        "Jun",                  // ABMON_6
        "Jul",                  // ABMON_7
        "Aug",                  // ABMON_8
        "Sep",                  // ABMON_9
        "Oct",                  // ABMON_10
        "Nov",                  // ABMON_11
        "Dec",                  // ABMON_12
        "",                     // ERA
        "",                     // ERA_D_FMT
        "",                     // ERA_D_T_FMT
        "",                     // ERA_T_FMT
        "",                     // ALT_DIGITS
        ".",                    // RADIXCHAR
        "",                     // THOUSEP
        "^[yY]",                // YESEXPR
        "^[nN]",                // NOEXPR
        "-",                    // CRNCYSTR
    };
    static_assert(sizeof(values) / sizeof(*values) == CRNCYSTR + 1);
    return item >= 0 && item <= CRNCYSTR ? const_cast<char*>(values[item]) : empty;
}

char* nl_langinfo(nl_item item) {
    return langinfo(item, __tunix_mb_cur_max() == 4);
}

char* nl_langinfo_l(nl_item item, locale_t locale) {
    return langinfo(item, __tunix_locale_utf8(locale));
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

// Both installed locale profiles share byte collation and English messages.
int strcoll_l(const char* left, const char* right, locale_t) {
    return strcoll(left, right);
}

size_t strxfrm_l(char* output, const char* input, size_t capacity, locale_t) {
    return strxfrm(output, input, capacity);
}

int strcasecmp_l(const char* left, const char* right, locale_t) {
    return strcasecmp(left, right);
}

int strncasecmp_l(const char* left, const char* right, size_t count, locale_t) {
    return strncasecmp(left, right, count);
}
}

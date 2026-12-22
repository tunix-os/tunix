// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <strings.h>
#include <locale.h>
#include <langinfo.h>
#include <wchar.h>
#include <wctype.h>
#include <ctype.h>
#include <time.h>
#include <limits.h>
#include <pthread.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool value, const char* label) {
    if (!value) {
        constexpr char prefix[] = "libc environment: FAILED ";
        write(2, prefix, sizeof(prefix) - 1);
        write(2, label, strlen(label));
        write(2, "\n", 1);
        _exit(100);
    }
}

uint32_t stop, ready;

void* mutate(void* argument) {
    char name[] = "TUNIX_ENV_TEST_0";
    name[sizeof(name) - 2] += uintptr_t(argument);
    __atomic_add_fetch(&ready, 1u, __ATOMIC_RELEASE);
    do {
        check(!setenv(name, "one", 1) && !strcmp(getenv(name), "one"), "thread set/get");
        check(!setenv(name, "two", 1) && !unsetenv(name), "thread replace/unset");
    } while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE));
    return nullptr;
}
}

extern "C" void libc_environment_tests() {
    check(environ, "startup environment");
    const auto child = fork();
    check(child >= 0, "environment test fork");
    if (!child) {
        check(!clearenv() && !environ, "clear environment");
        check(!setenv("A", "first", 1) && !strcmp(getenv("A"), "first"), "set/get");
        check(!setenv("A", "ignored", 0) && !strcmp(getenv("A"), "first"), "no overwrite");
        check(!setenv("A", getenv("A") + 1, 1) && !strcmp(getenv("A"), "irst"),
              "aliased replacement");
        char borrowed[] = "B=borrowed";
        check(!putenv(borrowed), "putenv");
        borrowed[2] = 'B';
        check(!strcmp(getenv("B"), "Borrowed"), "putenv uses caller buffer");
        check(!unsetenv("B") && borrowed[2] == 'B', "borrowed buffer not freed");
        char a[] = "D=first", b[] = "D=second";
        char* replacement[] = {a, b, nullptr};
        environ = replacement;
        check(!unsetenv("D") && !getenv("D"), "external vector and duplicates");
        check(!setenv("OWNED", "A=inside", 1), "owned interior source");
        char* interior = getenv("OWNED");
        check(!putenv(interior) && !unsetenv("OWNED") && !strcmp(getenv("A"), "inside"),
              "putenv retains interior owned storage");
        check(!unsetenv("A"), "release interior storage");
        check(setenv("bad=name", "x", 1) == -1 && errno == EINVAL, "invalid name");
        check(!clearenv(), "clear before locale");
        check(setlocale(LC_ALL, "") && !strcmp(setlocale(LC_ALL, nullptr), "C"),
              "default C locale");
        check(setlocale(LC_ALL, "POSIX") && localeconv()->decimal_point[0] == '.' &&
                  localeconv()->frac_digits == CHAR_MAX,
              "POSIX locale conventions");
        check(!setenv("LANG", "unsupported", 1) && !setlocale(LC_ALL, ""), "unsupported locale");
        check(!strcmp(setlocale(LC_ALL, nullptr), "C"), "failed locale unchanged");
        check(!setenv("LC_ALL", "C", 1) && setlocale(LC_ALL, ""), "locale precedence");
        check(!unsetenv("LC_ALL") && !setenv("LC_NUMERIC", "POSIX", 1) &&
                  setlocale(LC_NUMERIC, "") && !setlocale(LC_ALL, ""),
              "category selection");
        check(!setenv("LC_CTYPE", "C.utf8", 1) && setlocale(LC_CTYPE, "") && MB_CUR_MAX == 4 &&
                  !strcmp(nl_langinfo(CODESET), "UTF-8"),
              "UTF-8 locale from environment");
        char* mixed = strdup(setlocale(LC_ALL, nullptr));
        check(mixed && setlocale(LC_ALL, "C") && MB_CUR_MAX == 1 && setlocale(LC_ALL, mixed) &&
                  MB_CUR_MAX == 4 && !strcmp(setlocale(LC_NUMERIC, nullptr), "C"),
              "restore mixed locale");
        free(mixed);
        wchar_t converted;
        check(mbrtowc(&converted, "\303\251", 2, nullptr) == 2 && converted == 0xe9,
              "UTF-8 conversion through selected locale");
        const locale_t global = duplocale(LC_GLOBAL_LOCALE);
        const locale_t ascii = newlocale(LC_CTYPE_MASK, "C", global);
        check(global && ascii && uselocale(ascii) == LC_GLOBAL_LOCALE && MB_CUR_MAX == 1 &&
                  !strcmp(nl_langinfo_l(CODESET, global), "UTF-8") &&
                  !strcmp(getlocalename_l(LC_CTYPE, global), "C.UTF-8") &&
                  !strcmp(getlocalename_l(LC_CTYPE, ascii), "C") &&
                  mbrtowc(&converted, "\303\251", 2, nullptr) == (size_t)-1 && errno == EILSEQ,
              "thread locale override");
        const auto alpha = wctype_l("alpha", global);
        check(alpha && !iswalpha(L'\u00e9') && !iswctype_l(L'\u00e9', alpha, ascii) &&
                  iswctype_l(L'\u00e9', alpha, global) &&
                  towctrans_l(L'\u00e9', wctrans_l("toupper", global), global) == L'\u00c9' &&
                  towupper_l(L'\u00e9', ascii) == L'\u00e9' && isalpha_l('e', ascii) &&
                  uselocale(nullptr) == ascii,
              "wide locale arguments select explicit properties and leave TLS unchanged");
        char formatted[8];
        struct tm date{};
        date.tm_year = 126;
        check(strftime_l(formatted, sizeof(formatted), "%Y", &date, global) == 4 &&
                  !strcmp(formatted, "2026") &&
                  !strcmp(strerror_l(EINVAL, ascii), strerror(EINVAL)) &&
                  !strcasecmp_l("abc", "ABC", global) && strcoll_l("a", "b", ascii) < 0,
              "explicit calendar, message and collation APIs");
        check(uselocale(nullptr) == ascii && uselocale(LC_GLOBAL_LOCALE) == ascii &&
                  MB_CUR_MAX == 4,
              "restore global locale");
        freelocale(ascii);
        freelocale(global);
        char transformed[4];
        check(strxfrm(transformed, "abcd", 3) == 4 && !memcmp(transformed, "abc", 3) &&
                  strcoll("a", "b") < 0 && !strcasecmp("aBc", "AbC") &&
                  !strncasecmp("ABx", "abY", 2),
              "C collation/case");
        check(!clearenv(), "clear locale environment");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status, "environment child status");
    pthread_t workers[4];
    for (unsigned i = 0; i < 4; ++i) {
        check(!pthread_create(&workers[i], nullptr, mutate, reinterpret_cast<void*>(uintptr_t(i))),
              "thread");
    }
    while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) != 4) {
        sched_yield();
    }
    for (unsigned i = 0; i < 4; ++i) {
        const auto forked = fork();
        check(forked >= 0, "fork with environment mutation");
        if (!forked) {
            check(!setenv("CHILD", "okay", 1) && !strcmp(getenv("CHILD"), "okay") && !clearenv(),
                  "child environment lock recovery");
            _exit(0);
        }
        check(waitpid(forked, &status, 0) == forked && !status, "mutating child status");
    }
    __atomic_store_n(&stop, 1u, __ATOMIC_RELEASE);
    for (auto worker : workers) {
        check(!pthread_join(worker, nullptr), "join");
    }
    const char marker[] = "userspace: libc environment/locale/fork passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <cassert>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <initializer_list>

// This host comparison is restricted to the shared x86-64 LP64 tm layout.
static_assert(sizeof(tm) == 56 && offsetof(tm, tm_gmtoff) == 40 && offsetof(tm, tm_zone) == 48);
extern "C" int __tunix_secs_to_tm(long long, tm*);
extern "C" long long __tunix_tm_to_secs(const tm*);
extern "C" size_t tunix_test_strftime(char*, size_t, const char*, const tm*);

namespace {
uint64_t state = 0x43786d1ab032c9ULL;
unsigned comparisons;

uint64_t random_bits() {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

void fields(const tm& a, const tm& b) {
    assert(a.tm_year == b.tm_year && a.tm_mon == b.tm_mon && a.tm_mday == b.tm_mday);
    assert(a.tm_hour == b.tm_hour && a.tm_min == b.tm_min && a.tm_sec == b.tm_sec);
    assert(a.tm_wday == b.tm_wday && a.tm_yday == b.tm_yday);
}

void compare(time_t seconds, bool format) {
    tm native{}, host{};
    assert(!__tunix_secs_to_tm(seconds, &native) && gmtime_r(&seconds, &host));
    fields(native, host);
    assert(__tunix_tm_to_secs(&native) == seconds);
    // glibc spells the UTC zone returned by gmtime "GMT". Compare identical labels.
    native.tm_zone = host.tm_zone = "UTC";
    if (format) {
        const char* formats[] = {"%a %A %b %B %c %C %d %D %e %F", "%g %G %H %I %j %m %M",
                                 "%p %r %R %s %S %T %u %U %V %w %W %x %X %y %Y %z %Z %%",
                                 "%Od %EY %n %t"};
        for (const char* pattern : formats) {
            char actual[256], expected[256];
            const auto a = tunix_test_strftime(actual, sizeof(actual), pattern, &native);
            const auto b = strftime(expected, sizeof(expected), pattern, &host);
            if (a != b || strcmp(actual, expected)) {
                std::fprintf(stderr, "calendar mismatch at %ld: %s / %s\n", seconds, actual,
                             expected);
                std::abort();
            }
            for (size_t limit = 0; limit <= a + 1; ++limit) {
                memset(actual, 'X', sizeof(actual));
                const auto count = tunix_test_strftime(actual + 1, limit, pattern, &native);
                assert(actual[0] == 'X' && actual[limit + 1] == 'X');
                assert(count == (limit > a ? a : 0));
            }
            ++comparisons;
        }
    }
    ++comparisons;
}
}

int main() {
    setenv("TZ", "UTC0", 1);
    tzset();
    for (unsigned i = 0; i < 20000; ++i) {
        compare(time_t(random_bits() % 2000000000000000ULL) - 1000000000000000LL, false);
    }
    for (unsigned i = 0; i < 2000; ++i) {
        compare(time_t(random_bits() % 25245561600ULL) - 11676096000LL, true);
    }
    for (time_t seconds :
         {time_t(-1), time_t(0), time_t(951782400), time_t(2147483647), time_t(4107542400)}) {
        compare(seconds, true);
    }
    for (int day : {INT_MIN, -100000, 0, 1, 100000, INT_MAX}) {
        tm native{};
        native.tm_year = 100;
        native.tm_mday = day;
        tm host = native;
        const auto seconds = __tunix_tm_to_secs(&native);
        assert(seconds == timegm(&host));
        assert(!__tunix_secs_to_tm(seconds, &native));
        fields(native, host);
        ++comparisons;
    }
    tm output{};
    assert(__tunix_secs_to_tm(INT64_MIN, &output) == -1);
    assert(__tunix_secs_to_tm(INT64_MAX, &output) == -1);
    std::printf("PASS: %u native calendar/host comparisons and bounded formatting\n", comparisons);
}

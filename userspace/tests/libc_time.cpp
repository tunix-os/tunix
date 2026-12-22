// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <limits.h>
#include <unistd.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool okay, const char* label) {
    if (!okay) {
        constexpr char prefix[] = "libc calendar: FAILED ";
        write(2, prefix, sizeof(prefix) - 1);
        write(2, label, strlen(label));
        write(2, "\n", 1);
        _exit(105);
    }
}

void* worker(void* other) {
    const time_t seconds = 951782400;
    const auto* value = gmtime(&seconds);
    check(value && value != other && value->tm_year == 100 && value->tm_mon == 1 &&
              value->tm_mday == 29 && value->tm_yday == 59,
          "thread-local leap day");
    return nullptr;
}
}

extern "C" void libc_time_tests() {
    static_assert(sizeof(tm) == 56 && __builtin_offsetof(tm, tm_gmtoff) == 40 &&
                  __builtin_offsetof(tm, tm_zone) == 48);
    const char* previous = getenv("TZ");
    char* saved = previous ? strdup(previous) : nullptr;
    check(!previous || saved, "save timezone");
    check(!setenv("TZ", "UTC0", 1), "select UTC");
    tzset();
    time_t seconds = -1;
    tm value{};
    check(gmtime_r(&seconds, &value) == &value && value.tm_year == 69 && value.tm_mon == 11 &&
              value.tm_mday == 31 && value.tm_hour == 23 && value.tm_min == 59 &&
              value.tm_sec == 59 && value.tm_wday == 3 && !value.tm_isdst && !value.tm_gmtoff &&
              !strcmp(value.tm_zone, "UTC"),
          "pre-epoch conversion");
    errno = 0;
    check(timegm(&value) == -1 && !errno, "valid negative-one timestamp");
    char text[128];
    check(strftime(text, sizeof(text), "%F %T %a %j %z %Z", &value) == 37 &&
              !strcmp(text, "1969-12-31 23:59:59 Wed 365 +0000 UTC"),
          "calendar formatting");
    // Buffer size zero must not dereference output; short buffers stay bounded.
    check(!strftime(nullptr, 0, "%F", &value), "zero formatting capacity");
    memset(text, 'X', sizeof(text));
    check(!strftime(text + 1, 4, "%F", &value) && text[0] == 'X' && text[5] == 'X',
          "short formatting buffer");
    seconds = INT64_MAX;
    const tm before = value;
    check(!gmtime_r(&seconds, &value) && errno == EOVERFLOW &&
              !memcmp(&before, &value, sizeof(value)),
          "conversion overflow rollback");
    value = {};
    value.tm_year = INT_MAX;
    value.tm_mon = INT_MAX;
    const tm invalid = value;
    check(timegm(&value) == -1 && errno == EOVERFLOW && !memcmp(&invalid, &value, sizeof(value)),
          "normalization overflow rollback");
    value = {};
    value.tm_year = 100;
    value.tm_mon = 2;
    value.tm_mday = 0;
    check(timegm(&value) == 951782400 && value.tm_mon == 1 && value.tm_mday == 29,
          "normalize leap day");
    check(mktime(&value) == 951782400, "UTC mktime");
    seconds = 0;
    const auto* initial = gmtime(&seconds);
    pthread_t thread;
    check(initial && !pthread_create(&thread, nullptr, worker, const_cast<tm*>(initial)) &&
              !pthread_join(thread, nullptr) && initial->tm_year == 70,
          "independent calendar storage");
    check(!setenv("TZ", ":/etc/tunix-missing-zone", 1), "select missing timezone file");
    check(!localtime_r(&seconds, &value) && errno == ENOENT && mktime(&value) == -1 &&
              errno == ENOENT && gmtime_r(&seconds, &value),
          "missing timezone reported, UTC independent");
    check(!setenv("TZ", "", 1) && localtime(&seconds), "empty timezone UTC");
    check(!unsetenv("TZ") && localtime(&seconds), "default timezone UTC");
    check(!timezone && !daylight && !strcmp(tzname[0], "UTC"), "default timezone globals");
    check(!setenv("TZ", "<+0545>-5:45", 1), "fixed fractional offset");
    const time_t epoch = 0;
    check(localtime_r(&epoch, &value) && value.tm_hour == 5 && value.tm_min == 45 &&
              value.tm_gmtoff == 20700 && !strcmp(value.tm_zone, "+0545") && mktime(&value) == 0,
          "quoted offset and round trip");
    check(timezone == -20700 && !daylight && !strcmp(tzname[0], "+0545"),
          "mktime publishes timezone globals");
    check(!setenv("TZ", "EST5EDT,M3.2.0,M11.1.0", 1), "recurring US time zone");
    tzset();
    check(timezone == 18000 && daylight && !strcmp(tzname[0], "EST") && !strcmp(tzname[1], "EDT"),
          "tzset publishes standard and daylight names");
    const time_t before_spring = 1710053999, spring = before_spring + 1;
    check(localtime_r(&before_spring, &value) && value.tm_hour == 1 && value.tm_min == 59 &&
              !value.tm_isdst && value.tm_gmtoff == -18000 && !strcmp(value.tm_zone, "EST"),
          "before DST begins");
    check(localtime_r(&spring, &value) && value.tm_hour == 3 && value.tm_isdst == 1 &&
              value.tm_gmtoff == -14400 && !strcmp(value.tm_zone, "EDT"),
          "DST begins");
    value.tm_hour = 2;
    value.tm_min = 30;
    value.tm_isdst = -1;
    check(mktime(&value) == spring + 1800 && value.tm_hour == 3 && value.tm_min == 30,
          "normalize spring gap forwards");
    const time_t overlap = 1730611800;
    check(localtime_r(&overlap, &value) && value.tm_hour == 1 && value.tm_min == 30 &&
              value.tm_isdst == 1 && mktime(&value) == overlap,
          "first occurrence in fall overlap");
    value.tm_isdst = 0;
    check(mktime(&value) == overlap + 3600 && !value.tm_isdst && value.tm_hour == 1,
          "select second occurrence in fall overlap");
    check(!setenv("TZ", "AEST-10AEDT,M10.1.0,M4.1.0/3", 1), "southern hemisphere dates");
    const time_t january = 1705276800, july = 1721001600;
    check(localtime_r(&january, &value) && value.tm_isdst == 1 && value.tm_gmtoff == 39600 &&
              localtime_r(&july, &value) && !value.tm_isdst && value.tm_gmtoff == 36000,
          "DST season crosses New Year");
    check(!setenv("TZ", "AAA0BBB,J60/0,J61/0", 1), "Julian recurring dates");
    const time_t march = 1709251200, last_february = march - 1;
    check(localtime_r(&last_february, &value) && !value.tm_isdst && localtime_r(&march, &value) &&
              value.tm_isdst == 1,
          "Julian rule skips leap day");
    check(!unsetenv("TZ"), "reset timezone after recurring rules");
    check(difftime(INT64_MAX, INT64_MAX - 1) == 1 && difftime(INT64_MIN, INT64_MIN + 1) == -1 &&
              difftime(INT64_MAX, INT64_MIN) > 1.8e19,
          "difference without signed overflow or early rounding");
    check(saved ? !setenv("TZ", saved, 1) : !unsetenv("TZ"), "restore timezone");
    free(saved);
    tm parsed{};
    const char* tail = strptime("2026-11-17 21:45:03 UTC!", "%F %T %Z", &parsed);
    check(tail && !strcmp(tail, "!") && parsed.tm_year == 126 && parsed.tm_mon == 10 &&
              parsed.tm_mday == 17 && parsed.tm_hour == 21 && parsed.tm_min == 45 &&
              parsed.tm_sec == 3 && parsed.tm_gmtoff == 0,
          "strptime numeric UTC");
    check(!strptime("2026-13-01", "%F", &parsed) && !strptime("PST", "%Z", &parsed),
          "strptime invalid ranges and named zones");
    tail = strptime("Tuesday November 17 2026", "%A %B %d %Y", &parsed);
    check(tail && !*tail && parsed.tm_mon == 10 && parsed.tm_wday == 2, "strptime C-locale names");
    constexpr char marker[] = "userspace: libc UTC calendar/formatting passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif

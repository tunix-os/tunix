// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <time.h>
#include <stdio.h>
#include <errno.h>
#include "upstream/musl/time/time_impl.h"

namespace {
thread_local tm calendar;
}

extern "C" {
time_t time(time_t* output) {
    timespec value;
    if (clock_gettime(CLOCK_REALTIME, &value))
        return -1;
    if (output)
        *output = value.tv_sec;
    return value.tv_sec;
}

struct tm* gmtime_r(const time_t* seconds, struct tm* result) {
    struct tm converted{};

    if (__tunix_secs_to_tm(*seconds, &converted)) {
        errno = EOVERFLOW;
        return nullptr;
    }
    converted.tm_zone = "UTC";
    *result = converted;
    return result;
}

struct tm* gmtime(const time_t* seconds) {
    return gmtime_r(seconds, &calendar);
}

struct tm* __tunix_localtime(const time_t*, struct tm*);

struct tm* localtime(const time_t* seconds) {
    return __tunix_localtime(seconds, &calendar);
}

time_t timegm(struct tm* value) {
    const time_t seconds = __tunix_tm_to_secs(value);

    struct tm converted{};

    if (!gmtime_r(&seconds, &converted)) {
        return -1;
    }
    *value = converted;
    return seconds;
}

double difftime(time_t end, time_t start) {
    // Subtract before rounding without overflowing signed time_t.
    if (end >= start) {
        return double(uint64_t(end) - uint64_t(start));
    }
    return -double(uint64_t(start) - uint64_t(end));
}
}

extern "C" char* asctime_r(const tm* value, char* output) {
    if (!value || !output || unsigned(value->tm_wday) >= 7 || unsigned(value->tm_mon) >= 12) {
        errno = EINVAL;
        return nullptr;
    }
    const long year = 1900L + value->tm_year;
    if (year < 0 || year > 9999) {
        errno = EOVERFLOW;
        return nullptr;
    }
    static const char weekdays[] = "SunMonTueWedThuFriSat";
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    if (snprintf(output, 26, "%.3s %.3s%3d %02d:%02d:%02d %4ld\n", weekdays + value->tm_wday * 3,
                 months + value->tm_mon * 3, value->tm_mday, value->tm_hour, value->tm_min,
                 value->tm_sec, year) != 25) {
        errno = EOVERFLOW;
        return nullptr;
    }
    return output;
}

extern "C" char* asctime(const tm* value) {
    static thread_local char output[26];
    return asctime_r(value, output);
}

extern "C" char* ctime_r(const time_t* seconds, char* output) {
    tm value;
    return localtime_r(seconds, &value) ? asctime_r(&value, output) : nullptr;
}

extern "C" char* ctime(const time_t* seconds) {
    tm value;
    return __tunix_localtime(seconds, &value) ? asctime(&value) : nullptr;
}

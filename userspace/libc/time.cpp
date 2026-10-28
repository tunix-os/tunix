#include <time.h>
#include <errno.h>
#include "upstream/musl/time/time_impl.h"

extern "C" bool __tunix_utc_environment();

namespace {
thread_local tm calendar;

bool utc() {
    if (__tunix_utc_environment()) {
        return true;
    }
    errno = ENOTSUP;
    return false;
}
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

struct tm* localtime_r(const time_t* seconds, struct tm* result) {
    return utc() ? gmtime_r(seconds, result) : nullptr;
}

struct tm* localtime(const time_t* seconds) {
    return localtime_r(seconds, &calendar);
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

time_t mktime(struct tm* value) {
    return utc() ? timegm(value) : -1;
}

double difftime(time_t end, time_t start) {
    // Subtract before rounding without overflowing signed time_t.
    if (end >= start) {
        return double(uint64_t(end) - uint64_t(start));
    }
    return -double(uint64_t(start) - uint64_t(end));
}

void tzset() {
    // No cached timezone state: environment reads share its existing fork-safe lock.
    utc();
}
}

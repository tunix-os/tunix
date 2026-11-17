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
    check(!setenv("TZ", "America/New_York", 1), "select unsupported timezone");
    check(!localtime_r(&seconds, &value) && errno == ENOTSUP && mktime(&value) == -1 &&
              errno == ENOTSUP && gmtime_r(&seconds, &value),
          "unsupported timezone rejected, UTC independent");
    check(!setenv("TZ", "", 1) && localtime(&seconds), "empty timezone UTC");
    check(!unsetenv("TZ") && localtime(&seconds), "default timezone UTC");
    check(difftime(INT64_MAX, INT64_MAX - 1) == 1 && difftime(INT64_MIN, INT64_MIN + 1) == -1 &&
              difftime(INT64_MAX, INT64_MIN) > 1.8e19,
          "difference without signed overflow or early rounding");
    check(saved ? !setenv("TZ", saved, 1) : !unsetenv("TZ"), "restore timezone");
    free(saved);
    tm parsed{};
    const char* tail = strptime("2026-11-17 21:45:03 UTC!", "%F %T %Z", &parsed);
    check(tail && !strcmp(tail, "!") && parsed.tm_year == 126 && parsed.tm_mon == 10 &&
              parsed.tm_mday == 17 && parsed.tm_hour == 21 && parsed.tm_min == 45 &&
              parsed.tm_sec == 3 && parsed.tm_gmtoff == 0, "strptime numeric UTC");
    check(!strptime("2026-13-01", "%F", &parsed) &&
              !strptime("PST", "%Z", &parsed), "strptime invalid ranges and named zones");
    tail = strptime("Tuesday November 17 2026", "%A %B %d %Y", &parsed);
    check(tail && !*tail && parsed.tm_mon == 10 && parsed.tm_wday == 2,
          "strptime C-locale names");
    constexpr char marker[] = "userspace: libc UTC calendar/formatting passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif

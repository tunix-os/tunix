#pragma once
#define TIMER_ABSTIME TU_TIMER_ABSTIME
#include <tunix.h>

#define CLOCKS_PER_SEC 1000000L
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1

struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year;
    int tm_wday, tm_yday, tm_isdst;
    long tm_gmtoff;
    const char* tm_zone;
};

#ifdef __cplusplus
extern "C" {
#endif
clock_t clock(void);
int clock_getcpuclockid(pid_t, clockid_t*);
int clock_settime(clockid_t, const struct timespec*);
int clock_nanosleep(clockid_t, int, const struct timespec*, struct timespec*);
int clock_getres(clockid_t, struct timespec*);
struct tm* gmtime(const time_t*);
struct tm* gmtime_r(const time_t*, struct tm*);
struct tm* localtime(const time_t*);
struct tm* localtime_r(const time_t*, struct tm*);
time_t time(time_t*);
char* asctime(const struct tm*);
char* asctime_r(const struct tm*, char*);
char* ctime(const time_t*);
char* ctime_r(const time_t*, char*);
time_t timegm(struct tm*);
time_t mktime(struct tm*);
double difftime(time_t, time_t);
size_t strftime(char*, size_t, const char*, const struct tm*);
char* strptime(const char*, const char*, struct tm*);
void tzset(void);
#ifdef __cplusplus
}
#endif

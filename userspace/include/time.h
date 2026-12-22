// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#define TIMER_ABSTIME TU_TIMER_ABSTIME
#include <tunix.h>
#include <locale.h>

#define CLOCKS_PER_SEC 1000000L
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1

typedef uint64_t timer_t;
struct sigevent;
struct itimerspec {
    struct timespec it_interval, it_value;
};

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
size_t strftime_l(char*, size_t, const char*, const struct tm*, locale_t);
int timer_create(clockid_t, struct sigevent*, timer_t*);
int timer_delete(timer_t);
int timer_gettime(timer_t, struct itimerspec*);
int timer_settime(timer_t, int, const struct itimerspec*, struct itimerspec*);
int timer_getoverrun(timer_t);
char* strptime(const char*, const char*, struct tm*);
extern char* tzname[2];
extern long timezone;
extern int daylight;
void tzset(void);
#ifdef __cplusplus
}
#endif

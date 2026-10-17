#pragma once
#include <time.h>

/* Private names keep imported arithmetic separate from public libc symbols. */
#define __secs_to_tm __tunix_secs_to_tm
#define __tm_to_secs __tunix_tm_to_secs
#define __year_to_secs __tunix_year_to_secs
#define __month_to_secs __tunix_month_to_secs
#define __strftime_l __tunix_strftime_c
#define __strftime_fmt_1 __tunix_strftime_field

#ifdef __cplusplus
extern "C" {
#endif
int __secs_to_tm(long long, struct tm*);
long long __tm_to_secs(const struct tm*);
long long __year_to_secs(long long, int*);
int __month_to_secs(int, int);
size_t __strftime_l(char*, size_t, const char*, const struct tm*, int);
#ifdef __cplusplus
}
#endif

/* C-locale data only; this does not expose a partial nl_langinfo ABI. */
enum {
    ABDAY_1,
    DAY_1 = ABDAY_1 + 7,
    ABMON_1 = DAY_1 + 7,
    MON_1 = ABMON_1 + 12,
    D_T_FMT = MON_1 + 12,
    D_FMT,
    T_FMT,
    AM_STR,
    PM_STR,
    T_FMT_AMPM
};

static inline const char* __tunix_time_text(int item) {
    static const char* const text[] = {"Sun",      "Mon",        "Tue",
                                       "Wed",      "Thu",        "Fri",
                                       "Sat",      "Sunday",     "Monday",
                                       "Tuesday",  "Wednesday",  "Thursday",
                                       "Friday",   "Saturday",   "Jan",
                                       "Feb",      "Mar",        "Apr",
                                       "May",      "Jun",        "Jul",
                                       "Aug",      "Sep",        "Oct",
                                       "Nov",      "Dec",        "January",
                                       "February", "March",      "April",
                                       "May",      "June",       "July",
                                       "August",   "September",  "October",
                                       "November", "December",   "%a %b %e %H:%M:%S %Y",
                                       "%m/%d/%y", "%H:%M:%S",   "AM",
                                       "PM",       "%I:%M:%S %p"};
    return text[item];
}

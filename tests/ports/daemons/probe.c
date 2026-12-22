// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int check_job_identity(void) {
    const struct passwd* account = getpwnam("cron-test");
    const struct group* team = getgrnam("cron-team");
    if (!account || !team || account->pw_uid == 0 || getuid() != account->pw_uid ||
        geteuid() != account->pw_uid || getgid() != account->pw_gid ||
        getegid() != account->pw_gid || setuid(0) != -1 || errno != EPERM)
        return 1;

    gid_t groups[2];
    const int count = getgroups(2, groups);
    int have_team = 0;
    for (int i = 0; i < count; ++i) {
        if (groups[i] != team->gr_gid && groups[i] != account->pw_gid)
            return 1;
        have_team |= groups[i] == team->gr_gid;
    }
    if (!have_team)
        return 1;

    const int spool = open("/var/spool/cron/cron-test", O_RDONLY);
    if (spool >= 0) {
        close(spool);
        return 1;
    }
    if (errno != EACCES)
        return 1;
    puts("cron-user-ok");
    return 0;
}

static int check_zoneinfo(void) {
    const time_t july = 1719835200;    /* 2024-07-01 12:00 UTC. */
    const time_t january = 1798804800; /* 2027-01-01 12:00 UTC. */
    struct tm local;

    if (setenv("TZ", "America/New_York", 1) || !localtime_r(&july, &local) || local.tm_hour != 8 ||
        local.tm_gmtoff != -14400 || !local.tm_isdst || mktime(&local) != july)
        return 1;

    if (setenv("TZ", "US/Eastern", 1) || !localtime_r(&january, &local) || local.tm_hour != 7 ||
        local.tm_gmtoff != -18000 || local.tm_isdst)
        return 1;

    /* IANA 2026f records Cuba skipping the November 2026 clock change. */
    if (setenv("TZ", "America/Havana", 1) || !localtime_r(&january, &local) || local.tm_hour != 8 ||
        local.tm_gmtoff != -14400 || mktime(&local) != january)
        return 1;

    /* This disposable root starts without a system zone. Never replace an
       existing selection. Keep the same process across changes to exercise
       libc's per-thread selector and shared TZif snapshot. */
    if (symlink("/usr/share/zoneinfo/Asia/Tokyo", "/etc/localtime"))
        return 1;
    int failed = unsetenv("TZ") || !localtime_r(&january, &local) || local.tm_hour != 21 ||
                 local.tm_gmtoff != 32400 || mktime(&local) != january || setenv("TZ", "", 1) ||
                 !localtime_r(&january, &local) || local.tm_hour != 12 ||
                 setenv("TZ", "America/New_York", 1) || !localtime_r(&january, &local) ||
                 local.tm_hour != 7 || unsetenv("TZ") || !localtime_r(&january, &local) ||
                 local.tm_hour != 21;
    if (unlink("/etc/localtime") || failed)
        return 1;
    tzset();
    if (!localtime_r(&january, &local) || local.tm_hour != 12 || local.tm_gmtoff)
        return 1;
    puts("installed timezone data passed");
    return 0;
}

int main(int argc, char** argv) {
    if (argc != 2)
        return 2;
    if (strcmp(argv[1], "delay") == 0)
        return sleep(1) != 0;
    if (strcmp(argv[1], "identity") == 0)
        return check_job_identity();
    if (strcmp(argv[1], "zoneinfo") == 0)
        return check_zoneinfo();

    char* end;
    errno = 0;
    const long long seconds = strtoll(argv[1], &end, 10);
    if (errno || !*argv[1] || *end)
        return 2;
    const struct timespec utc = {.tv_sec = seconds};
    if (clock_settime(CLOCK_REALTIME, &utc) < 0) {
        perror("clock_settime");
        return 1;
    }
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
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
    const struct passwd *account = getpwnam("cron-test");
    const struct group *team = getgrnam("cron-team");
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

int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    if (strcmp(argv[1], "delay") == 0)
        return sleep(1) != 0;
    if (strcmp(argv[1], "identity") == 0)
        return check_job_identity();

    char *end;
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

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <grp.h>
#include <termios.h>
#include <sys/ioctl.h>

int tunix_pattern_test(void);

/* Exercise syscall-backed libc helpers against Tunix, not Linux's ABI. */
static int native_helpers(void) {
    char first[] = "/var/busybox-XXXXXX", second[] = "/var/busybox-XXXXXX";
    int a = mkstemp(first), b = mkstemp(second);
    struct stat st;
    if (a < 0 || b < 0 || !strcmp(first, second) || fstat(a, &st) || (st.st_mode & 0777) != 0600)
        return 1;
    if (close(a) || close(b) || unlink(first) || unlink(second))
        return 2;
    char invalid[] = "/var/invalid";
    if (mkstemp(invalid) != -1 || errno != EINVAL)
        return 3;
    struct timeval bad[2] = {{0, 1000000}, {0, 0}};
    if (utimes("/var", bad) != -1 || errno != EINVAL)
        return 4;
    time_t epoch = 0;
    char calendar[26];
    if (!ctime_r(&epoch, calendar) || strcmp(calendar, "Thu Jan  1 00:00:00 1970\n"))
        return 5;
    if (!getgrgid(0) || !getgrnam("root") || getgrgid(1234) || getgrnam("absent"))
        return 6;
    return 0;
}

int main(void) {
    int helpers = native_helpers();
    if (helpers) {
        printf("busybox-suite: FAILED helpers case=%d\n", helpers);
        return 1;
    }
    int pattern_status = tunix_pattern_test();
    if (pattern_status) {
        printf("busybox-suite: FAILED patterns line=%d\n", pattern_status);
        return 1;
    }
    char* env[] = {"PATH=/bin", "HOME=/", "TERM=dumb", "TZ=UTC0", "PS1=busybox-test$ ", NULL};
    pid_t child = fork();
    if (child < 0)
        return 1;
    if (!child) {
        char* args[] = {"sh", "/etc/busybox-tests", NULL};
        execve("/bin/busybox", args, env);
        perror("exec busybox");
        _exit(127);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("busybox-suite: FAILED shell status=%d\n", status);
        return 1;
    }
    child = fork();
    if (child < 0)
        return 1;
    if (!child) {
        if (setgroups(0, NULL) || setgid(1000) || setuid(1000))
            _exit(126);
        char* args[] = {"sh", "-c", "if touch /var/busybox-denied; then exit 1; fi", NULL};
        execve("/bin/busybox", args, env);
        _exit(127);
    }
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return 2;
    puts("busybox-suite: unprivileged filesystem denial passed");
    child = fork();
    if (child < 0)
        return 1;
    if (!child) {
        if (setsid() < 0 || ioctl(0, TIOCSCTTY, 0) < 0)
            _exit(126);
        char* interactive[] = {"sh", "-i", NULL};
        execve("/bin/busybox", interactive, env);
        _exit(127);
    }
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return 3;
    puts("busybox-suite: interactive canonical input passed");
    char* args[] = {"root-demo", NULL};
    execve("/bin/root-demo-original", args, env);
    return 127;
}

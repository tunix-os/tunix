// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <tunix.h>
#include <tunix/process_info.h>

static int sample(pid_t group, uint64_t* rss, uint64_t* disk) {
    struct tunix_process_query_v2 query = {.version = 2, .bytes = sizeof(query)};
    uint64_t total = 0;
    do {
        if (tunix_process_query_v2(&query))
            return -1;
        for (unsigned i = 0; i < query.count; ++i) {
            const struct tunix_process_info_v2* p = query.records + i;
            if (p->base.pgid == group && (p->base.valid & TU_PROCESS_RSS_VALID))
                total += p->resident_bytes;
        }
    } while (query.count);
    if (total > *rss)
        *rss = total;
    struct statvfs fs;
    if (statvfs(".", &fs))
        return -1;
    uint64_t used = (fs.f_blocks - fs.f_bfree) * fs.f_frsize;
    if (used > *disk)
        *disk = used;
    return 0;
}

/* The fixture boots an autologin shell. Drop every group and UID before the
   build so writes into compiler installation directories fail as in a login. */
int main(void) {
    char work[] = "/tmp/gnu-build-XXXXXX";
    if (setgroups(0, NULL) || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000) ||
        !mkdtemp(work) || chdir(work)) {
        perror("prepare ordinary build user");
        return 1;
    }
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    char jobs[32];
    if (cpus < 1 || snprintf(jobs, sizeof(jobs), "%ld", cpus) < 0 ||
        setenv("TUNIX_BUILD_JOBS", jobs, 1))
        return 1;
    struct timespec start, end, delay = {.tv_nsec = 250000000};
    if (clock_gettime(CLOCK_MONOTONIC, &start))
        return 1;
    pid_t child = fork();
    if (child == -1)
        return 1;
    if (!child) {
        int input = open("/dev/null", O_RDONLY);
        if (input < 0 || dup2(input, STDIN_FILENO) < 0 || setpgid(0, 0))
            _exit(126);
        if (input != STDIN_FILENO)
            close(input);
        execl("/bin/sh", "sh", "/usr/share/native-build.sh", (char*)NULL);
        _exit(126);
    }
    uint64_t peak_rss = 0, peak_disk = 0;
    int status, valid = 1;
    for (;;) {
        pid_t got = waitpid(child, &status, WNOHANG);
        if (got == child)
            break;
        if (got == -1 && errno != EINTR)
            return 1;
        if (sample(child, &peak_rss, &peak_disk))
            valid = 0;
        nanosleep(&delay, NULL);
    }
    if (clock_gettime(CLOCK_MONOTONIC, &end))
        return 1;
    long elapsed_ms = (end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000;
    fprintf(stderr,
            "build metrics: elapsed_ms=%ld sampled_group_rss_bytes=%llu "
            "sampled_filesystem_used_bytes=%llu valid=%d\n",
            elapsed_ms, (unsigned long long)peak_rss, (unsigned long long)peak_disk, valid);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Only linked into the private training pair. Keep one writable descriptor
// per compilation unit before the service enters capability mode. Do not
// grant any pathname access to the confined worker or change init's timeout.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ROOT "/tmp/tunix-pgo"
static char profile[sizeof(ROOT "/" GCOV_UNIT) + 32];
static int output = -1;

static void __attribute__((constructor)) prepare(void) {
    char dir[sizeof(ROOT) + 32];
    if (!mkdir(ROOT, 01777))
        chmod(ROOT, 01777);
    snprintf(dir, sizeof dir, ROOT "/%ld", (long)getpid());
    if (!mkdir(dir, 0700)) {
        snprintf(profile, sizeof profile, "%s/" GCOV_UNIT, dir);
        int fd = open(profile, O_RDWR | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            // Leave a gap after the contiguous startup delegation vector.
            output = fcntl(fd, F_DUPFD_CLOEXEC, fd + 1);
            close(fd);
        }
    }
    if (output < 0)
        dprintf(2, "gcov output unavailable: %d\n", errno);
}

extern FILE* __real_fopen(const char*, const char*);

FILE* __wrap_fopen(const char* path, const char* mode) {
    if (output >= 0 && !strcmp(path, profile)) {
        int fd = output;
        output = -1;
        return fdopen(fd, "r+b");
    }
    return __real_fopen(path, mode);
}

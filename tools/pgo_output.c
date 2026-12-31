// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Linked only into training binaries. Tunix libgcov has neither mkdir-on-open
// nor interprocess file locks. GCC can dump before fork or exec, and a child
// can dump without running any constructors. Create the %p directory on the
// first counter open in each process, including a fork child.
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ROOT "/tmp/tunix-pgo/"
extern FILE* __real_fopen(const char*, const char*);

FILE* __wrap_fopen(const char* path, const char* mode) {
    if (!strncmp(path, ROOT, sizeof(ROOT) - 1)) {
        static _Atomic pid_t prepared;
        int saved = errno;
        pid_t pid = getpid();
        if (prepared != pid) {
            char directory[sizeof(ROOT) + 20];
            if (snprintf(directory, sizeof(directory), ROOT "%ld", (long)pid) > 0 &&
                (mkdir(directory, 0700) == 0 || errno == EEXIST))
                prepared = pid;
        }
        errno = saved;
    }
    return __real_fopen(path, mode);
}

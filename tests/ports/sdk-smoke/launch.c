// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Small matched-build startup benchmark, separate from the API assertions. */
#include <dlfcn.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static unsigned long long now(void) {
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time))
        return 0;
    return (unsigned long long)time.tv_sec * 1000000000 + time.tv_nsec;
}

int main(void) {
    /* Keep the same source and clean pages live across independent execs. */
    void* module = dlopen("/usr/lib/sdk-test/plugin.so", RTLD_NOW);
    int (*page)(unsigned) = module ? (int (*)(unsigned))dlsym(module, "plugin_page") : NULL;
    if (!page || page(0) != 0x12 || page(255) != 0x34)
        return 80;
    unsigned long long total = 0;
    for (unsigned repeat = 0; repeat < 32; ++repeat) {
        int ready[2], release[2];
        if (pipe(ready) || pipe(release))
            return 81;
        char ready_fd[16], release_fd[16];
        snprintf(ready_fd, sizeof(ready_fd), "%d", ready[1]);
        snprintf(release_fd, sizeof(release_fd), "%d", release[0]);
        unsigned long long start = now();
        pid_t child = fork();
        if (child < 0)
            return 82;
        if (!child) {
            close(ready[0]);
            close(release[1]);
            char* args[] = {"/usr/bin/sdk-leaf", ready_fd, release_fd, NULL};
            execv(args[0], args);
            _exit(83);
        }
        close(ready[1]);
        close(release[0]);
        char byte;
        if (read(ready[0], &byte, 1) != 1 || byte != 'x')
            return 84;
        total += now() - start;
        if (write(release[1], &byte, 1) != 1)
            return 85;
        close(ready[0]);
        close(release[1]);
        int status;
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
            return 86;
    }
    printf("SDK image startup: iterations=32 mean_ns=%llu\n", total / 32);
    return dlclose(module) ? 87 : 0;
}

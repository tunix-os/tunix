// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void require(int condition, const char* context) {
    if (!condition) {
        fprintf(stderr, "tpkg fixture failure: %s (errno %d)\n", context, errno);
        exit(1);
    }
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--wait-second")) {
        sleep(1);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--probe")) {
        puts("native packaged ELF");
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--hold-probe")) {
        puts("old image running");
        fflush(stdout);
        for (int second = 0; second < 30; ++second) {
            if (!access(argv[2], F_OK)) {
                puts("old image resumed");
                return 0;
            }
            sleep(1);
        }
        return 1;
    }

    int output[2];
    require(!pipe(output), "create transaction status pipe");
    pid_t child = fork();
    require(child >= 0, "start interruptible installation");
    if (!child) {
        close(output[0]);
        require(dup2(output[1], STDOUT_FILENO) == STDOUT_FILENO, "redirect tpkg status");
        close(output[1]);
        if (argc == 3 && !strcmp(argv[1], "--replace"))
            execl("/usr/bin/tpkg", "tpkg", "add", "--replace", argv[2], (char*)NULL);
        else
            execl("/usr/bin/tpkg", "tpkg", "add", "interrupted-1.tpkg", (char*)NULL);
        _exit(127);
    }
    close(output[1]);
    FILE* status = fdopen(output[0], "r");
    require(status != NULL, "open tpkg status stream");
    char line[128];
    int prepared = 0;
    while (fgets(line, sizeof(line), status)) {
        if (!strcmp(line, "tpkg: transaction prepared\n")) {
            prepared = 1;
            require(!kill(child, SIGKILL), "kill installer after durable intent");
            break;
        }
    }
    int exit_status;
    require(!fclose(status) && waitpid(child, &exit_status, 0) == child && prepared &&
                WIFSIGNALED(exit_status) && WTERMSIG(exit_status) == SIGKILL,
            "interrupted package publication");
    return 0;
}

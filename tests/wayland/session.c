// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Exercise admission in actual processes. A fork child shares the login and
 * foreground group. After setsid and exec it still has the same login UID. */
#include <errno.h>
#include <poll.h>
#include <pty.h>
#include <sys/ioctl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <tunix/seat.h>
#include <tunix/process_info.h>
#include <unistd.h>

static int refused(void) {
    struct tunix_seat_offer offer;
    return tunix_offer_seat(&offer) < 0 && errno == EPERM;
}

/* Keep updating the rest of the screen while its first row receives actual
 * PTY line-discipline echo. Save/restore and each batch use one write. */
static int echo_load(void) {
    static const char header[] = "\033[?25l\033[H\033[2J\303\251 e\314\201 \347\225\214";
    if (write(1, header, sizeof(header) - 1) != sizeof(header) - 1)
        return 1;
    pid_t worker = fork();
    if (worker < 0)
        return 1;
    if (!worker) {
        unsigned frame = 0;
        for (;;) {
            char batch[160];
            // Keep each update within one PTY transfer so kernel-generated
            // echo can arrive between updates without splitting a cursor save.
            size_t used = snprintf(batch, sizeof(batch), "\0337\033[%uH", 5 + frame % 16);
            memset(batch + used, (frame / 16) % 26 + 'A', 120);
            used += 120;
            batch[used++] = '\033';
            batch[used++] = '8';
            if (write(1, batch, used) != (ssize_t)used)
                _exit(1);
            ++frame;
            struct timespec interval = {.tv_nsec = 2000000};
            nanosleep(&interval, NULL);
        }
    }
    char line[64];
    const ssize_t read_count = read(0, line, sizeof(line));
    kill(worker, SIGTERM);
    waitpid(worker, NULL, 0);
    return read_count > 0 ? 0 : 1;
}

/* Give every history row a distinct true-color background. One-screen offsets
 * can then be checked on the real scanout without parsing terminal text. */
static int scrollback(void) {
    struct winsize size;
    if (ioctl(0, TIOCGWINSZ, &size) || !size.ws_row)
        return 1;
    fputs("\033[?25l\033[H\033[2J", stdout);
    for (unsigned row = 0; row < 3u * size.ws_row; ++row)
        printf("\033[48;2;%u;%u;%um \033[0m\n", 80 + (row >> 16), (row >> 8) & 255, row & 255);
    if (fflush(stdout))
        return 1;
    char line[16];
    return read(0, line, sizeof(line)) > 0 ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "scrollback"))
        return scrollback();
    if (argc == 2 && !strcmp(argv[1], "echo-load"))
        return echo_load();
    if (argc == 2 && !strcmp(argv[1], "tty-size")) {
        struct winsize size;
        if (ioctl(0, TIOCGWINSZ, &size) || tcgetsid(0) != getsid(0) || tcgetpgrp(0) != getpgrp())
            return 1;
        printf("%u %u\n", size.ws_row, size.ws_col);
        return 0;
    }
    if (argc == 2 &&
        (!strcmp(argv[1], "kill-policy") || !strcmp(argv[1], "kill-suspended-policy"))) {
        const bool suspended = !strcmp(argv[1], "kill-suspended-policy");
        if (suspended) {
            puts("fixture: switch to text before policy kill");
            fflush(stdout);
            sleep(5);
        }
        struct tunix_process_query query = {.version = TU_PROCESS_INFO_VERSION,
                                            .bytes = sizeof(query)};
        while (!tunix_process_query(&query) && query.count) {
            for (unsigned i = 0; i < query.count; ++i) {
                const struct tunix_process_info* record = &query.records[i];
                if (record->ppid == 1 && !strcmp(record->name, "display-srv")) {
                    puts("fixture: killing active display policy");
                    fflush(stdout);
                    if (kill(record->pid, SIGKILL))
                        return 77;
                    // Policy retirement should close the compositor's control
                    // lane, causing it to retire us rather than this child exiting.
                    for (;;)
                        poll(NULL, 0, -1);
                }
            }
        }
        return 77;
    }
    if (argc == 2 && !strcmp(argv[1], "kill-compositor")) {
        puts("fixture: killing active compositor");
        fflush(stdout);
        return kill(getppid(), SIGKILL) ? 77 : 0;
    }
    if (argc == 2 && !strcmp(argv[1], "detached")) {
        int master, slave;
        if (!refused() || openpty(&master, &slave, NULL, NULL, NULL) ||
            ioctl(slave, TIOCSCTTY, 0) || tcgetpgrp(slave) != getpgrp())
            return 1;
        // The account now owns its PTY foreground, as in an SSH session.
        _exit(refused() ? 0 : 1); // Process retirement closes the controlling PTY.
    }
    if (argc == 2 && !strcmp(argv[1], "cede")) {
        int lifetime[2];
        if (pipe(lifetime))
            return 1;
        pid_t job = fork();
        if (!job) {
            char byte;
            close(lifetime[1]);
            while (read(lifetime[0], &byte, 1) < 0 && errno == EINTR) {
            }
            _exit(0);
        }
        close(lifetime[0]);
        if (job < 0 || setpgid(job, job) || tcsetpgrp(0, job)) {
            perror("cede foreground");
            return 77;
        }
        // Only authority withdrawal can wake the compositor. Its teardown
        // sends us HUP, which closes the pipe and releases the other job.
        for (;;)
            poll(NULL, 0, -1);
    }
    pid_t child = fork();
    if (!child) {
        if (!refused() || setsid() < 0)
            _exit(1);
        execl(argv[0], argv[0], "detached", NULL);
        _exit(1);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status))
        return 1;
    return WEXITSTATUS(status);
}

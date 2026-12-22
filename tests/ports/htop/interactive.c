// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Run on a disposable Tunix demo as root. Each monitor executes as UID 1000. */
#define _XOPEN_SOURCE_EXTENDED 1
#include <errno.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <locale.h>
#include <ncursesw/curses.h>
#include <tunix/process_info.h>

static const char process_name[] = "htop-\xe7\x95\x8c-e\xcc\x81";

static void check(int ok, const char* what) {
    if (!ok) {
        perror(what);
        exit(1);
    }
}

static long long milliseconds(void) {
    struct timespec now;
    check(clock_gettime(CLOCK_MONOTONIC, &now) == 0, "clock");
    return now.tv_sec * 1000LL + now.tv_nsec / 1000000;
}

static long long child_us(void) {
    struct rusage r;
    check(getrusage(RUSAGE_CHILDREN, &r) == 0, "getrusage");
    return (r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000000LL + r.ru_utime.tv_usec +
           r.ru_stime.tv_usec;
}

static void wide_terminal(void) {
    int master, status;
    struct winsize size = {.ws_row = 24, .ws_col = 80};
    pid_t child = forkpty(&master, NULL, NULL, &size);
    check(child >= 0, "wide forkpty");
    if (!child) {
        check(setlocale(LC_CTYPE, "C.UTF-8") != NULL, "UTF-8 locale");
        SCREEN* screen = newterm("tunix", stdout, stdin);
        check(screen && cbreak() != ERR && noecho() != ERR, "wide curses startup");
        check(waddwstr(stdscr, L"e\u0301\u754cX") != ERR && getcurx(stdscr) == 4 &&
                  wrefresh(stdscr) != ERR,
              "combining and wide character columns");
        wint_t key;
        wtimeout(stdscr, 2000);
        check(wget_wch(stdscr, &key) == OK && key == L'\u754c', "UTF-8 PTY input");
        check(wget_wch(stdscr, &key) == OK && key == L'\u0301', "combining PTY input");
        check(wget_wch(stdscr, &key) == ERR, "reject malformed PTY input");
        endwin();
        delscreen(screen);
        _exit(0);
    }

    char output[4096] = {0};
    size_t used = 0;
    const long long deadline = milliseconds() + 3000;
    while (!strstr(output, "e\xcc\x81\xe7\x95\x8cX")) {
        struct pollfd pfd = {master, POLLIN, 0};
        check(milliseconds() < deadline && used + 1 < sizeof(output), "receive wide curses output");
        if (poll(&pfd, 1, 100) > 0 && pfd.revents & POLLIN) {
            const ssize_t count = read(master, output + used, sizeof(output) - used - 1);
            check(count > 0, "read wide curses output");
            used += count;
            output[used] = 0;
        }
    }
    check(write(master, "\xe7", 1) == 1 && write(master, "\x95\x8c\xcc\x81\xff", 5) == 5,
          "write split UTF-8, combining mark and invalid byte");
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "wide curses PTY roundtrip");
    close(master);
    puts("wide curses UTF-8 PTY qualification passed");
}

static void monitor(int htop, pid_t sample) {
    const int interact = sample > 0;
    int master, status = 0;
    struct winsize size = {.ws_row = 25, .ws_col = 100};
    long long before = child_us();
    pid_t pid = forkpty(&master, NULL, NULL, &size);
    check(pid >= 0, "forkpty");
    if (!pid) {
        if (kill(1, 0) != -1 || errno != EPERM)
            _exit(90);
        setenv("HOME", "/tmp", 1);
        setenv("TERM", "tunix", 1);
        setenv("LC_ALL", "C.UTF-8", 1);
        if (interact) {
            char pid_arg[32];
            snprintf(pid_arg, sizeof(pid_arg), "%ld", (long)sample);
            execl("/usr/bin/htop", "htop", "-d", "2", "-p", pid_arg, NULL);
        } else if (htop)
            execl("/usr/bin/htop", "htop", "-d", "10", "-n", "5", NULL);
        else
            execl("/bin/top", "top", "-d", "1", "-n", "5", NULL);
        _exit(91);
    }

    char text[65536] = {0}, first_screen[4096] = {0};
    size_t used = 0;
    size_t first_used = 0;
    int step = 0, saw_header = 0, saw_wide = 0, saw_combining = 0;
    long long start = milliseconds(), next = start;
    while (1) {
        struct pollfd fd = {master, POLLIN, 0};
        int ready = poll(&fd, 1, 100);
        check(ready >= 0 || errno == EINTR, "poll");
        if (ready > 0 && (fd.revents & POLLIN)) {
            if (used > sizeof(text) / 2) {
                memmove(text, text + used - 512, 512);
                used = 512;
            }
            ssize_t n = read(master, text + used, sizeof(text) - used - 1);
            if (n > 0) {
                size_t copy = sizeof(first_screen) - 1 - first_used;
                if (copy > (size_t)n)
                    copy = (size_t)n;
                memcpy(first_screen + first_used, text + used, copy);
                first_used += copy;
                used += (size_t)n;
                text[used] = 0;
            }
        }
        pid_t done = waitpid(pid, &status, WNOHANG);
        check(done >= 0, "waitpid");
        if (done == pid)
            break;
        long long now = milliseconds();
        if (interact && now >= next) {
            saw_header |= strstr(text, "PID") != NULL;
            saw_wide |= strstr(text, "\xe7\x95\x8c") != NULL;
            saw_combining |= strstr(text, "e\xcc\x81") != NULL;
            if (!step && saw_header && saw_wide && saw_combining) {
                size.ws_row = 32;
                size.ws_col = 120;
                check(!ioctl(master, TIOCSWINSZ, &size), "resize");
                check(write(master, "P", 1) == 1, "sort");
                ++step;
            } else if (step == 1) {
                check(write(master, "\\", 1) == 1, "filter");
                ++step;
            } else if (step == 2 && strstr(text, "Filter")) {
                check(write(master, "htop\r", 5) == 5, "filter text");
                ++step;
            } else if (step == 3) {
                check(write(master, "q", 1) == 1, "quit");
                ++step;
            }
            next = now + 180;
        }
        if (now - start > 20000) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            fprintf(stderr,
                    "monitor timed out at step %d (header=%d wide=%d combining=%d)\n"
                    "initial screen: %s\n",
                    step, saw_header, saw_wide, saw_combining, first_screen);
            exit(1);
        }
    }
    close(master);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "monitor exit");
    check(!interact || step == 4, "interactive steps");
    printf("%s %s elapsed_ms=%lld child_cpu_us=%lld\n", htop ? "htop" : "top",
           interact ? "interactive" : "five refreshes", milliseconds() - start,
           child_us() - before);
}

static struct tunix_system_info_v4 memory_sample(void) {
    struct tunix_system_info_v4 sample = {.version = 4, .bytes = sizeof(sample)};
    check(tunix_system_query_v4(&sample) == 0, "system memory sample");
    check(sample.page_bytes && sample.managed_pages, "memory accounting");
    return sample;
}

static void cache_meter(void) {
    enum { blocks = 512, block_bytes = 65536 };

    static char data[block_bytes];
    struct tunix_system_info_v4 before = memory_sample();
    char name[] = "/tmp/htop-cache.XXXXXX";
    int fd = mkstemp(name);
    check(fd >= 0, "cache fixture");
    for (unsigned i = 0; i < blocks; ++i)
        check(write(fd, data, sizeof(data)) == sizeof(data), "populate file cache");
    struct tunix_system_info_v4 after = memory_sample();
    check(after.file_cache_pages >=
              before.file_cache_pages + blocks * block_bytes / (2 * after.page_bytes),
          "file cache accounted separately");
    check(after.available_pages <= after.managed_pages &&
              after.available_pages >= after.file_cache_pages,
          "cache contributes to available pages");
    check(close(fd) == 0 && unlink(name) == 0, "remove cache fixture");
}

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "--idle")) {
        const int ready_fd = atoi(argv[2]);
        check(write(ready_fd, "r", 1) == 1 && close(ready_fd) == 0, "signal sample exec");
        for (;;)
            pause();
    }
    check(!setgroups(0, NULL) && !setgid(1000) && !setuid(1000), "drop credentials");
    cache_meter();
    wide_terminal();
    int ready[2];
    check(pipe(ready) == 0, "sample readiness pipe");
    const pid_t sample = fork();
    check(sample >= 0, "fork Unicode observation fixture");
    if (!sample) {
        char fd_arg[32];
        close(ready[0]);
        snprintf(fd_arg, sizeof(fd_arg), "%d", ready[1]);
        execl("/usr/bin/htop-test", process_name, "--idle", fd_arg, NULL);
        _exit(91);
    }
    char ack;
    check(close(ready[1]) == 0 && read(ready[0], &ack, 1) == 1 && ack == 'r' &&
              close(ready[0]) == 0,
          "wait for sample exec");
    monitor(1, sample);
    check(kill(sample, SIGTERM) == 0 && waitpid(sample, NULL, 0) == sample,
          "retire Unicode observation fixture");
    monitor(0, 0);
    monitor(1, 0);
    puts("htop native PTY qualification passed");
    return 0;
}

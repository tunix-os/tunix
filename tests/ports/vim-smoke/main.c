// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Native guest checks. Host automation supplies real keyboard reports for UI. */
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <termcap.h>
#include <tunix/terminal_direct.h>

#if EINTR != 4 || EINVAL != 22 || EAGAIN != 11
#error errno names must be usable in preprocessor expressions
#endif
_Static_assert(EINTR == TU_EINTR && EINVAL == TU_EINVAL && EAGAIN == TU_EAGAIN, "native errno ABI");

#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            printf("Vim failure line=%u errno=%d: %s\n", __LINE__, errno, #c);                     \
            fflush(stdout);                                                                        \
            exit(73);                                                                              \
        }                                                                                          \
    } while (0)

static unsigned long long now(void) {
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (unsigned long long)t.tv_sec * 1000000000ull + t.tv_nsec;
}

static void dump(const char* path) {
    FILE* input = fopen(path, "r");
    if (input) {
        char line[1024];
        while (fgets(line, sizeof(line), input))
            fputs(line, stdout);
        fclose(input);
    }
}

static pid_t launch(const char* script, int swap, const char* recovery) {
    fflush(stdout);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int log = open("/home/vim-test.log", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (log < 0 || dup2(log, 1) < 0 || dup2(log, 2) < 0)
            _exit(125);
        close(log);
        struct winsize viewport;
        CHECK(!ioctl(0, TIOCGWINSZ, &viewport));
        char columns[16];
        snprintf(columns, sizeof(columns), "%u", viewport.ws_col);
        CHECK(!setenv("TUNIX_TEST_COLUMNS", columns, 1));
        if (recovery)
            execl("/usr/bin/vim", "vim", "-u", "NONE", "-i", "NONE", "-es", "-r", recovery, "-S",
                  script, (char*)0);
        else
            execl("/usr/bin/vim", "vim", "-u", "NONE", "-i", "NONE", swap ? "-N" : "-n", "-es",
                  "-S", script, (char*)0);
        dprintf(2, "Vim exec failed errno=%d\n", errno);
        _exit(126);
    }
    return child;
}

static void collected(pid_t child) {
    int status;
    pid_t result;
    do
        result = waitpid(child, &status, 0);
    while (result < 0 && errno == EINTR);
    CHECK(result == child);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("Vim child status=%d\n", status);
        dump("/home/vim-errors");
        dump("/home/vim-test.log");
        exit(74);
    }
}

static void run(const char* script) {
    collected(launch(script, 0, NULL));
}

static void recover_swap(void) {
    pid_t child = launch("/usr/share/vim-tests/crash.vim", 1, NULL);
    const unsigned long long deadline = now() + 10000000000ull;
    while (access("/home/vim-preserved", F_OK) && now() < deadline)
        usleep(1000);
    CHECK(!access("/home/vim-preserved", F_OK));
    CHECK(!access("/home/.vim-recover.txt.swp", F_OK));
    // Kill from the parent after :preserve, so no Vim exit cleanup runs.
    CHECK(!kill(child, SIGKILL));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status));
    collected(launch("/usr/share/vim-tests/recover.vim", 0, "/home/vim-recover.txt"));
    CHECK(!unlink("/home/.vim-recover.txt.swp"));
}

/* Executed by Vim's own job launcher, so these checks qualify its PTY/session
 * setup rather than a helper that allocated a different terminal for it. */
static int pty_child(void) {
    char name[32], input[80];
    struct winsize size;
    CHECK(isatty(0) && isatty(1) && isatty(2));
    CHECK(!ttyname_r(0, name, sizeof(name)) && !strncmp(name, "/dev/pts/", 9));
    CHECK(tcgetsid(0) == getsid(0) && tcgetpgrp(0) == getpgrp());
    CHECK(!ioctl(0, TIOCGWINSZ, &size));
    CHECK(size.ws_row == 8 && size.ws_col == 40);
    // Vim advertises its libvterm emulator to children, rather than the physical
    // Tunix console. Curses/Readline clients need that target terminfo entry.
    CHECK(getenv("TERM") && !strcmp(getenv("TERM"), "xterm"));
    CHECK(tgetent(NULL, "xterm-color") == 1 && tgetnum("Co") >= 8);
    CHECK(tgetent(NULL, "xterm-256color") == 1 && tgetnum("Co") == 256);
    CHECK(tgetent(NULL, getenv("TERM")) == 1);
    CHECK(tgetnum("Co") >= 8 && tgetstr("cl", NULL));
    alarm(15);
    puts("Vim-PTY-ready 8x40");
    while (fgets(input, sizeof(input), stdin)) {
        if (!strcmp(input, "ping\n"))
            puts("Vim-PTY-pong");
        else if (!strcmp(input, "size\n")) {
            CHECK(!ioctl(0, TIOCGWINSZ, &size));
            printf("Vim-PTY-size %ux%u\n", size.ws_row, size.ws_col);
        } else if (!strcmp(input, "quit\n")) {
            // Leave more than one transport chunk for job-exit tail draining.
            for (unsigned i = 0; i < 200; ++i)
                printf("tail %03u: terminal output survives child exit\n", i);
            puts("Vim-PTY-tail-complete");
            return 7;
        } else
            CHECK(0);
    }
    CHECK(0);
    return 1;
}

/* Host captures inspect the live cursor over X, including the off phase. */
static int cursor_test(void) {
    struct termios saved, raw;
    CHECK(!tcgetattr(0, &saved));
    raw = saved;
    cfmakeraw(&raw);
    CHECK(!tcsetattr(0, TCSANOW, &raw));
    const unsigned styles[] = {3, 2, 4, 1, 6, 2};
    for (unsigned stage = 0; stage < sizeof(styles) / sizeof(styles[0]); ++stage) {
        printf("\033[?25h\033[11;1H\033[0;37;40mX\033[11;1H\033[%u q%s", styles[stage],
               stage == 5 ? "\033[?25l" : "");
        CHECK(!fflush(stdout)); // The acknowledged write has painted the new shape.
        printf("\033[HCursor-stage-%u\033[11;1H", stage);
        CHECK(!fflush(stdout));
        char next;
        ssize_t count;
        do
            count = read(0, &next, 1);
        while (count < 0 && errno == EINTR);
        CHECK(count == 1);
    }
    printf("\033[3 q\033[?25h\033[H\033[2J");
    CHECK(!tcsetattr(0, TCSANOW, &saved));
    puts("Cursor shapes, blink phases and glyph restoration passed");
    return 0;
}

int main(int argc, char** argv) {
    CHECK(!setvbuf(stdout, NULL, _IOLBF, BUFSIZ));
    if (argc > 1 && !strcmp(argv[1], "cursor"))
        return cursor_test();
    if (argc > 1 && !strcmp(argv[1], "pty-child"))
        return pty_child();
    if (argc > 1 && !strcmp(argv[1], "verify")) {
        FILE* file = fopen("/home/vim-interactive.txt", "r");
        char line[128];
        CHECK(file && fgets(line, sizeof(line), file));
        CHECK(!strcmp(line, "Hello from native Vim!\n"));
        CHECK(fgets(line, sizeof(line), file) && !strcmp(line, "second line\n"));
        CHECK(fgetc(file) == EOF && !fclose(file));
        file = fopen("/home/vim-pty-keyboard.txt", "r");
        CHECK(file && fgets(line, sizeof(line), file));
        CHECK(!strcmp(line, "pty-input-ok\n") && fgetc(file) == EOF && !fclose(file));
        struct termios terminal;
        CHECK(!tcgetattr(0, &terminal));
        CHECK((terminal.c_lflag & (ICANON | ECHO | ISIG)) == (ICANON | ECHO | ISIG));
        file = fopen("/home/vim-redraw-seconds", "r");
        CHECK(file && fgets(line, sizeof(line), file) && !fclose(file));
        printf("Vim redraw frames=40 seconds=%s", line);
        printf("Vim interactive file and terminal restoration passed\n");
        return 0;
    }
    unsigned long long start = now();
    run("/usr/share/vim-tests/edit.vim");
    run("/usr/share/vim-tests/undo.vim");
    run("/usr/share/vim-tests/vim9.vim");
    run("/usr/share/vim-tests/terminal.vim");
    puts("Vim PTY sessions, I/O, resize, signals, tail output and pipe jobs passed");
    recover_swap();
    const unsigned long long scripts = now() - start;
    FILE* file = fopen("/home/vim-large.txt", "w");
    CHECK(file);
    for (unsigned i = 0; i < 50000; ++i)
        CHECK(fprintf(file, "row %05u alpha beta gamma: native Tunix editing\n", i) > 0);
    CHECK(!fclose(file));
    start = now();
    run("/usr/share/vim-tests/large.vim");
    const unsigned long long batch = now() - start;
    file = fopen("/home/vim-large.txt", "r");
    CHECK(file);
    char line[128];
    unsigned lines = 0;
    while (fgets(line, sizeof(line), file)) {
        CHECK(strstr(line, "omega beta gamma") && !strstr(line, "alpha"));
        ++lines;
    }
    CHECK(lines == 50000 && !fclose(file));
    printf("Vim batch editing/runtime/undo/libcall passed scripts_ns=%llu lines=%u batch_ns=%llu\n",
           scripts, lines, batch);
    return 0;
}

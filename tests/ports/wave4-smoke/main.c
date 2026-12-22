// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Runs against the installed shared libraries inside Tunix. Interactive modes
 * are driven by real emulated keyboard reports, not synthetic libc input. */
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <pthread.h>
#include <math.h>
#include <tunix/terminal_direct.h>
#include <curses.h>
#include <term.h>
#include <readline/readline.h>
#include <readline/history.h>

static unsigned checks;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(c)) {                                                                                \
            printf("Wave4 failure line=%u errno=%d: %s\n", __LINE__, errno, #c);                   \
            fflush(stdout);                                                                        \
            exit(73);                                                                              \
        }                                                                                          \
    } while (0)

static char output[8192];

static int execute_status(const char* program, const char* option, const char* script,
                          int expected) {
    int channel[2];
    CHECK(!pipe(channel));
    fflush(stdout);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(channel[0]);
        if (dup2(channel[1], 1) < 0 || dup2(channel[1], 2) < 0)
            _exit(125);
        close(channel[1]);
        execl(program, program, option, script, (char*)0);
        _exit(126);
    }
    close(channel[1]);
    size_t used = 0;
    for (;;) {
        char chunk[1024];
        ssize_t n = read(channel[0], chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR)
            continue;
        CHECK(n >= 0);
        if (!n)
            break;
        CHECK((size_t)n < sizeof(output) - used);
        memcpy(output + used, chunk, (size_t)n);
        used += (size_t)n;
    }
    close(channel[0]);
    output[used] = 0;
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    if (!WIFEXITED(status) ||
        (expected < 0 ? !WEXITSTATUS(status) : WEXITSTATUS(status) != expected)) {
        printf("Wave4 child status=%d output=%s\n", status, output);
        return -1;
    }
    return 0;
}

static int execute(const char* program, const char* option, const char* script) {
    return execute_status(program, option, script, 0);
}

static volatile int running;

static void* rng_worker(void* unused) {
    (void)unused;
    while (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) {
        random();
        rand();
    }
    return NULL;
}

static void* shell_worker(void* command) {
    return (void*)(intptr_t)system(command);
}

static void basic(void) {
    int integer = 0, count = 0;
    char word[4];
    double number;
    CHECK(sscanf("42 abc 0x1.8p2", "%d %3s %lf%n", &integer, word, &number, &count) == 3);
    CHECK(integer == 42 && !strcmp(word, "abc") && number == 6 && count == 14);
    CHECK(pow(2, 10) == 1024 && fmod(-17, 5) == -2);
    char state_a[130], state_b[258];
    char* original = initstate(123, state_a + 1, 128);
    CHECK(original != NULL);
    long first = random();
    CHECK(initstate(123, state_b + 1, 256) == state_a + 1);
    CHECK(setstate(state_a + 1) == state_b + 1);
    long second = random();
    srandom(123);
    CHECK(random() == first && random() == second);
    CHECK(setstate(original) == state_a + 1);
    srand(123);
    int value = rand();
    srand(123);
    CHECK(rand() == value && value >= 0 && value <= RAND_MAX);
    pthread_t worker;
    __atomic_store_n(&running, 1, __ATOMIC_RELEASE);
    CHECK(!pthread_create(&worker, NULL, rng_worker, NULL));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        random();
        rand();
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    __atomic_store_n(&running, 0, __ATOMIC_RELEASE);
    CHECK(!pthread_join(worker, NULL));
    CHECK(system(NULL) && system("exit 7") == (7 << 8));
    struct sigaction before_int, after_int;
    CHECK(!sigaction(SIGINT, NULL, &before_int));
    pthread_t shell_a, shell_b;
    CHECK(!pthread_create(&shell_a, NULL, shell_worker, "sleep 0.02; exit 9"));
    CHECK(!pthread_create(&shell_b, NULL, shell_worker, "sleep 0.02; exit 3"));
    void *status_a, *status_b;
    CHECK(!pthread_join(shell_a, &status_a) && !pthread_join(shell_b, &status_b));
    CHECK((intptr_t)status_a == (9 << 8) && (intptr_t)status_b == (3 << 8));
    CHECK(!sigaction(SIGINT, NULL, &after_int) && before_int.sa_handler == after_int.sa_handler);
    char directory[] = "/home/wave4-dir-XXXXXX", name[] = "/home/wave4-name-XXXXXX";
    CHECK(mkdtemp(directory) == directory && !rmdir(directory));
    CHECK(mktemp(name) == name && *name);
    int temporary = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(temporary >= 0 && !close(temporary) && !unlink(name));

    struct termios saved, raw;
    CHECK(!tcgetattr(0, &saved));
    raw = saved;
    CHECK(!cfsetspeed(&raw, B115200) && cfgetispeed(&raw) == B115200 &&
          cfgetospeed(&raw) == B115200);
    CHECK(cfsetospeed(&raw, 12345) == -1 && errno == EINVAL && cfgetospeed(&raw) == B115200);
    cfmakeraw(&raw);
    CHECK(!(raw.c_lflag & (ISIG | ICANON | ECHO)) && raw.c_cc[VMIN] == 1 && !raw.c_cc[VTIME]);
    CHECK(!tcsetattr(0, TCSADRAIN, &raw));
    struct termios actual;
    CHECK(!tcgetattr(0, &actual) && actual.c_ospeed == B115200 && actual.c_cflag == raw.c_cflag);
    CHECK(!tcsetattr(0, TCSAFLUSH, &saved) && !tcdrain(1));
    CHECK(tcflow(0, -1) == -1 && errno == EINVAL);
    CHECK(tcflow(0, TCOOFF) == -1 && errno == ENOTSUP);

    CHECK(!setenv("TERM", "tunix", 1));
    int error;
    CHECK(setupterm(NULL, 1, &error) == OK && error == 1);
    CHECK(tigetnum("cols") == 80 && tigetnum("lines") == 25 && tigetnum("colors") == 8);
    CHECK(!strcmp(tigetstr("clear"), "\033[H\033[2J"));
    CHECK(!strcmp(tparm(tigetstr("cup"), 2L, 3L), "\033[3;4H"));
    CHECK(!strcmp(tparm(tigetstr("setaf"), 1L), "\033[31m"));
    CHECK(tigetstr("smacs") == NULL);
    CHECK(!del_curterm(cur_term));
    using_history();
    add_history("first command");
    add_history("second command");
    CHECK(history_length == 2 && !strcmp(history_get(1)->line, "first command"));
    CHECK(!write_history("/home/wave4-history"));
    clear_history();
    CHECK(!read_history("/home/wave4-history") && history_length == 2);
    clear_history();
    CHECK(!strcmp(rl_library_version, "8.3"));

    CHECK(!execute(
        "/usr/bin/zsh", "-fc",
        "source /etc/zsh/zshrc; print -P -- \"$PROMPT\"; alias ls; alias u; "
        "[[ $COLORTERM == tunix ]] || exit 1; cd /home; eval u; [[ $PWD == / ]] || exit 2"));
    CHECK(strstr(output, "root@tunix") && strstr(output, "\033[32m") && strstr(output, "\033[36m"));
    CHECK(strstr(output, "ls='ls --color=auto'") && strstr(output, "u='cd ..'"));

    CHECK(!execute(
        "/usr/bin/zsh", "-fc",
        "a=(one two three); [[ ${#a} == 3 ]] && print -r -- ${a[2]}; print $((2.0 ** 10)); print $((17 % 5)); print pipeline | /bin/cat; sleep 0 & wait"));
    CHECK(strstr(output, "two\n") && strstr(output, "1024") && strstr(output, "2\n") &&
          strstr(output, "pipeline\n"));
    CHECK(!execute(
        "/usr/bin/zsh", "-fc",
        "zmodload zsh/parameter; zmodload zsh/stat; zmodload zsh/datetime; print -r -- modules-ok; ulimit -s"));
    CHECK(strstr(output, "modules-ok") && !strstr(output, "failed"));
    CHECK(!execute(
        "/usr/bin/zsh", "-fc",
        "t=$(print command-substitution); print -r -- $t; /bin/cat =(print temporary-substitution); print stored > /home/wave4-a > /home/wave4-b; [[ $(</home/wave4-a) == stored && $(</home/wave4-b) == stored ]]"));
    CHECK(strstr(output, "command-substitution") && strstr(output, "temporary-substitution"));
    CHECK(!execute("/usr/bin/zsh", "-fc", "/bin/cat <(print zsh-stream)"));
    CHECK(strstr(output, "zsh-stream"));
    CHECK(!execute("/usr/bin/zsh", "-fc",
                   "mkfifo /tmp/zsh-fifo && [[ -p /tmp/zsh-fifo ]] || exit 1; "
                   "print token > /tmp/zsh-fifo & read token < /tmp/zsh-fifo; "
                   "wait; rm /tmp/zsh-fifo; [[ $token == token ]]"));
    CHECK(!execute("/usr/bin/zsh", "-fc",
                   "zmodload zsh/system; [[ $errnos[22] == EINVAL ]] || exit 1; "
                   "zsystem supports flock && : >/tmp/wave4-lock && "
                   "zsystem flock -f lockfd /tmp/wave4-lock && zsystem flock -u $lockfd || exit 2; "
                   "syserror EINVAL"));
    CHECK(strstr(output, "Invalid argument"));
    CHECK(!setenv("BC_LINE_LENGTH", "0", 1));
    FILE* script = fopen("/home/wave4.bc", "w");
    CHECK(script && fputs("scale=40\n1/7\n2^256\nsqrt(2)\nquit\n", script) >= 0 && !fclose(script));
    CHECK(!execute("/usr/bin/bc", "-q", "/home/wave4.bc"));
    CHECK(
        strstr(output, ".1428571428571428571428571428571428571428") &&
        strstr(output,
               "115792089237316195423570985008687907853269984665640564039457584007913129639936") &&
        strstr(output, "1.4142135623730950488016887242096980785696"));
    printf("Wave4 native terminal/library/shell suite passed: checks=%u\n", checks);
}

static void interactive(const char* mode) {
    if (!strcmp(mode, "readline")) {
        char* line = readline("wave4-readline> ");
        CHECK(line && !strcmp(line, "hello world"));
        add_history(line);
        free(line);
        line = readline("wave4-history> ");
        CHECK(line && !strcmp(line, "hello world"));
        free(line);
        struct tunix_terminal_direct_stats stats;
        tunix_terminal_direct_statistics(&stats);
        printf(
            "Wave4 terminal path: requests=%llu completed=%llu waits=%llu read_deliveries=%llu\n",
            (unsigned long long)stats.requests, (unsigned long long)stats.completed,
            (unsigned long long)stats.waits, (unsigned long long)stats.read_deliveries);
        puts("Wave4 Readline editing/history passed");
    } else if (!strcmp(mode, "suspend")) {
        char* line = readline("wave4-suspend> ");
        CHECK(line && !strcmp(line, "resumed"));
        free(line);
        puts("Wave4 Readline suspend/resume passed");
    } else {
        struct termios original, restored;
        CHECK(!tcgetattr(0, &original));
        CHECK(initscr() && raw() == OK && noecho() == OK && keypad(stdscr, TRUE) == OK);
        CHECK(halfdelay(1) == OK);
        struct timespec started, finished;
        CHECK(!clock_gettime(CLOCK_MONOTONIC, &started));
        CHECK(getch() == ERR && !clock_gettime(CLOCK_MONOTONIC, &finished));
        const int64_t elapsed =
            (finished.tv_sec - started.tv_sec) * 1000000000 + finished.tv_nsec - started.tv_nsec;
        CHECK(elapsed >= 80000000 && elapsed < 2000000000 && raw() == OK);
        CHECK(start_color() == OK && init_pair(1, COLOR_CYAN, COLOR_BLACK) == OK);
        CHECK(attron(COLOR_PAIR(1)) == OK &&
              mvaddstr(2, 3, "Wave4 curses: press Right then q") == OK);
        CHECK(refresh() == OK);
        CHECK(getch() == KEY_RIGHT && getch() == 'q');
        CHECK(endwin() == OK && !tcgetattr(0, &restored));
        CHECK(original.c_lflag == restored.c_lflag && original.c_iflag == restored.c_iflag);
        printf("Wave4 curses timed-poll ns=%lld\n", (long long)elapsed);
        puts("Wave4 curses keyboard/color/restore passed");
    }
}

int main(int argc, char** argv) {
    if (argc == 2)
        interactive(argv[1]);
    else
        basic();
    return 0;
}

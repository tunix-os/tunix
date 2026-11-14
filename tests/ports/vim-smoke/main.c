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
#include <termios.h>
#include <tunix/terminal_direct.h>

#if EINTR != 4 || EINVAL != 22 || EAGAIN != 11
#error errno names must be usable in preprocessor expressions
#endif
_Static_assert(EINTR == TU_EINTR && EINVAL == TU_EINVAL && EAGAIN == TU_EAGAIN, "native errno ABI");

#define CHECK(c) do { if (!(c)) { printf("Vim failure line=%u errno=%d: %s\n", __LINE__, errno, #c); fflush(stdout); exit(73); } } while (0)

static unsigned long long now(void) {
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (unsigned long long)t.tv_sec * 1000000000ull + t.tv_nsec;
}

static void dump(const char* path) {
    FILE* input = fopen(path, "r");
    if (input) {
        char line[1024];
        while (fgets(line, sizeof(line), input)) fputs(line, stdout);
        fclose(input);
    }
}

static pid_t launch(const char* script, int swap, const char* recovery) {
    fflush(stdout);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int log = open("/home/vim-test.log", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (log < 0 || dup2(log, 1) < 0 || dup2(log, 2) < 0) _exit(125);
        close(log);
        if (recovery)
            execl("/usr/bin/vim", "vim", "-u", "NONE", "-i", "NONE", "-es", "-r", recovery, "-S", script, (char*)0);
        else
            execl("/usr/bin/vim", "vim", "-u", "NONE", "-i", "NONE", swap ? "-N" : "-n", "-es", "-S", script, (char*)0);
        dprintf(2, "Vim exec failed errno=%d\n", errno);
        _exit(126);
    }
    return child;
}

static void collected(pid_t child) {
    int status;
    pid_t result;
    do result = waitpid(child, &status, 0); while (result < 0 && errno == EINTR);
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

int main(int argc, char** argv) {
    CHECK(!setvbuf(stdout, NULL, _IOLBF, BUFSIZ));
    if (argc > 1 && !strcmp(argv[1], "verify")) {
        FILE* file = fopen("/home/vim-interactive.txt", "r");
        char line[128];
        CHECK(file && fgets(line, sizeof(line), file));
        CHECK(!strcmp(line, "Hello from native Vim!\n"));
        CHECK(fgets(line, sizeof(line), file) && !strcmp(line, "second line\n"));
        CHECK(fgetc(file) == EOF && !fclose(file));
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
    printf("Vim batch editing/runtime/undo/libcall passed scripts_ns=%llu lines=%u batch_ns=%llu\n", scripts, lines, batch);
    return 0;
}

/* Run on a disposable Tunix demo as root. Each monitor executes as UID 1000. */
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

static void check(int ok, const char *what) {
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
    return (r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000000LL +
           r.ru_utime.tv_usec + r.ru_stime.tv_usec;
}

static void monitor(int htop, int interact) {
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
        if (interact)
            execl("/usr/bin/htop", "htop", "-d", "2", NULL);
        else if (htop)
            execl("/usr/bin/htop", "htop", "-d", "10", "-n", "5", NULL);
        else
            execl("/bin/top", "top", "-d", "1", "-n", "5", NULL);
        _exit(91);
    }

    char text[65536] = {0};
    size_t used = 0;
    int step = 0;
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
                used += (size_t)n;
                text[used] = 0;
            }
        }
        pid_t done = waitpid(pid, &status, WNOHANG);
        check(done >= 0, "waitpid");
        if (done == pid) break;
        long long now = milliseconds();
        if (interact && now >= next) {
            if (!step && strstr(text, "PID") && strstr(text, "htop")) {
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
            fprintf(stderr, "monitor timed out at step %d: %.1800s\n", step, text + (used > 1800 ? used - 1800 : 0));
            exit(1);
        }
    }
    close(master);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "monitor exit");
    check(!interact || step == 4, "interactive steps");
    printf("%s %s elapsed_ms=%lld child_cpu_us=%lld\n", htop ? "htop" : "top",
           interact ? "interactive" : "five refreshes", milliseconds()-start, child_us()-before);
}

int main(void) {
    check(!setgroups(0, NULL) && !setgid(1000) && !setuid(1000), "drop credentials");
    monitor(1, 1);
    monitor(0, 0);
    monitor(1, 0);
    puts("htop native PTY qualification passed");
    return 0;
}

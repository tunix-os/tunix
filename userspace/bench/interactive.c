// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Target-side scheduler probe. The producer retains its absolute release grid
// when late, so a long stall cannot silently delete a missed frame.
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <tunix/sync.h>
#include <tunix/sysctl.h>

enum { samples = 120, max_competitors = 6 };

static pid_t children[max_competitors + 1];
static unsigned live;
static volatile sig_atomic_t stopping;

static void stop(int sig) {
    (void)sig;
    stopping = 1;
}

static void fail(const char* where) {
    perror(where);
    for (unsigned i = 0; i < live; ++i)
        kill(children[i], SIGKILL);
    exit(1);
}

static int64_t now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        fail("clock_gettime");
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int compare(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return (x > y) - (x < y);
}

static void report(unsigned hz, unsigned hogs, int mixed, int surface, const char* phase,
                   int64_t* values) {
    qsort(values, samples, sizeof(*values), compare);
    printf(
        "sched-latency hz=%u competitors=%u writer=%d surface=%d phase=%s p50_us=%lld p95_us=%lld p99_us=%lld max_us=%lld\n",
        hz, hogs, mixed, surface, phase, (long long)values[59] / 1000,
        (long long)values[113] / 1000, (long long)values[118] / 1000,
        (long long)values[119] / 1000);
}

static pid_t spawn(void) {
    pid_t child = fork();
    if (child < 0)
        fail("fork");
    if (child)
        children[live++] = child;
    else
        live = 0;
    return child;
}

// Stand-in for a compositor's damage pass. Keep a private XRGB surface and
// alpha-blend one moving 96x64 rectangle. No display hardware is involved.
static void paint_frame(unsigned frame) {
    static uint32_t pixels[180][320];
    const unsigned x = (frame * 3) % 225, y = (frame * 2) % 117;
    const uint32_t color = (frame + 1) * 0x10101;
    for (unsigned r = y; r < y + 64; ++r)
        for (unsigned c = x; c < x + 96; ++c) {
            uint32_t old = pixels[r][c];
            pixels[r][c] = (old & color) + (((old ^ color) & 0xfefefe) >> 1);
        }
    __asm__ volatile("" : : "m"(pixels) : "memory");
}

static void run(unsigned hz, unsigned hogs, int send_fd, int receive_fd, int mixed, int surface) {
    int reply[2], counts[2];
    if (pipe(reply) || pipe(counts))
        fail("pipe");
    if (!spawn()) {
        close(send_fd);
        close(reply[0]);
        for (unsigned i = 0; i < samples; ++i) {
            unsigned char sequence;
            if (read(receive_fd, &sequence, 1) != 1 || sequence != i)
                _exit(2);
            int64_t consumed = now();
            if (surface)
                paint_frame(i);
            if (write(reply[1], &consumed, sizeof(consumed)) != sizeof(consumed))
                _exit(3);
        }
        _exit(0);
    }
    close(reply[1]);
    for (unsigned i = 0; i < hogs; ++i) {
        if (!spawn()) {
            close(counts[0]);
            uint64_t iterations = 0;
            if (mixed && i == 0) {
                // Buffered file writes plus CPU competitors, no per-write sync.
                char path[] = "/var/tmp/sched-XXXXXX";
                int fd = mkstemp(path);
                if (fd < 0)
                    fail("create buffered load");
                static unsigned char data[65536];
                size_t partial = 0;
                while (!stopping) {
                    off_t at = (iterations % 64) * sizeof(data) + partial;
                    ssize_t wrote = pwrite(fd, data + partial, sizeof(data) - partial, at);
                    if (wrote == -1 && errno == EINTR)
                        continue;
                    if (wrote <= 0) {
                        dprintf(2, "buffered load offset=%lld completed=%llu errno=%d\n",
                                (long long)at, (unsigned long long)iterations, errno);
                        fail("buffered load write");
                    }
                    partial += wrote;
                    if (partial == sizeof(data)) {
                        ++iterations;
                        partial = 0;
                    }
                }
                if (close(fd) || unlink(path))
                    fail("buffered load cleanup");
            } else {
                while (!stopping) {
                    __asm__ volatile("" ::: "memory");
                    ++iterations;
                }
            }
            uint64_t result[] = {i, iterations};
            _exit(write(counts[1], result, sizeof(result)) == sizeof(result) ? 0 : 4);
        }
    }
    close(counts[1]);
    const int64_t period = 1000000000 / hz, start = now();
    int64_t release = start + period;
    int64_t jitter[samples], delivery[samples], total[samples];
    unsigned skipped = 0;
    for (unsigned char i = 0; i < samples; ++i) {
        int64_t delay;
        while ((delay = release - now()) > 0) {
            struct timespec interval = {delay / 1000000000, delay % 1000000000};
            if (nanosleep(&interval, NULL) && errno != EINTR)
                fail("nanosleep");
        }
        int64_t publish = now(), consumed;
        if (write(send_fd, &i, 1) != 1 ||
            read(reply[0], &consumed, sizeof(consumed)) != sizeof(consumed))
            fail("frame");
        int64_t complete = now();
        jitter[i] = publish - release;
        delivery[i] = consumed - publish;
        total[i] = complete - release;
        unsigned missed = (complete - release) / period;
        skipped += missed;
        release += (1 + missed) * period;
    }
    int64_t elapsed = now() - start;
    for (unsigned i = 1; i < live; ++i)
        if (kill(children[i], SIGUSR1))
            fail("signal");
    unsigned long long sum = 0, minimum = ~0ull, writes = 0;
    for (unsigned i = 0; i < hogs; ++i) {
        uint64_t result[2];
        if (read(counts[0], result, sizeof(result)) != sizeof(result) || !result[1])
            fail("progress");
        uint64_t iterations = result[1];
        if (mixed && result[0] == 0) {
            writes = iterations;
            continue;
        }
        sum += iterations;
        if (iterations < minimum)
            minimum = iterations;
    }
    while (live) {
        int status;
        pid_t child = children[live - 1];
        if (waitpid(child, &status, 0) != child || status)
            fail("waitpid");
        --live;
    }
    report(hz, hogs, mixed, surface, "release", jitter);
    report(hz, hogs, mixed, surface, surface ? "pipe-to-consumer" : "pty-to-consumer", delivery);
    report(hz, hogs, mixed, surface, "roundtrip", total);
    printf(
        "sched-frames hz=%u competitors=%u writer=%d surface=%d completed=%d skipped=%u elapsed_us=%lld iterations=%llu least=%llu writes64k=%llu\n",
        hz, hogs, mixed, surface, samples, skipped, (long long)elapsed / 1000, sum,
        hogs ? minimum : 0, writes);
    close(counts[0]);
    close(reply[0]);
}

static int echo_probe(unsigned hogs) {
    for (unsigned i = 0; i < hogs; ++i)
        if (!spawn())
            for (;;)
                __asm__ volatile("" ::: "memory");
    puts("echo probe ready");
    fflush(stdout);
    char line[80];
    if (!fgets(line, sizeof(line), stdin))
        fail("console input");
    for (unsigned i = 0; i < live; ++i)
        kill(children[i], SIGKILL);
    while (live)
        waitpid(children[--live], NULL, 0);
    for (unsigned i = 0; i < 32; ++i)
        if (line[i] != (i % 2 ? 'x' : 'z'))
            return 2;
    if (line[32] != '\n' || line[33])
        return 2;
    puts("echo probe passed");
    return 0;
}

// The same bounded helpers used by libc. Its fault-contained startup probe
// must already have qualified the instruction before we execute it here.
extern int __tunix_mwaitx(uint32_t*, uint32_t, uint32_t);
extern int __tunix_umwait(uint32_t*, uint32_t, uint32_t);

static int qualify(void) {
    struct tunix_wait_info info = {0};
    if (tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, (uintptr_t)&info, 0, 0, 0, 0) ||
        (info.cpus != 2 && info.cpus != 4) || !info.tsc_hz)
        return 1;
    uint64_t usable = tunix_sync_usable_waits();
    _Alignas(64) uint32_t word = 0;
    const char* backend;
    if (usable == TU_WAIT_MWAITX && __tunix_mwaitx(&word, 0, 512))
        backend = "mwaitx";
    else if (usable == TU_WAIT_WAITPKG && __tunix_umwait(&word, 0, 512))
        backend = "waitpkg";
    else
        return 1;
    struct tunix_sysctl_request get = {0};
    get.version = TUNIX_SYSCTL_VERSION;
    get.bytes = sizeof(get);
    get.operation = TU_SYSCTL_READ;
    strcpy(get.name, "kern.sched.request_ns");
    struct tunix_sysctl_request request = get;
    if (tunix_sysctl(&request))
        return 1;
    uint64_t initial = request.value;
    for (unsigned i = 0; i < 2; ++i) {
        request = get;
        request.operation = TU_SYSCTL_WRITE;
        request.value = i ? 20000001 : 249999;
        if (!tunix_sysctl(&request) || errno != ERANGE)
            return 1;
    }
    request = get;
    if (tunix_sysctl(&request) || request.value != initial)
        return 1;
    printf("scheduler qualification passed backend=%s\n", backend);
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "qualify"))
        return qualify();
    if (argc == 2 && !strcmp(argv[1], "echo"))
        return echo_probe(6);
    // The invoking shell may already own a controlling terminal.
    pid_t session = fork();
    if (session < 0)
        fail("session fork");
    if (session) {
        int status;
        if (waitpid(session, &status, 0) != session || status)
            return 1;
        puts("scheduler interactive probe passed");
        return 0;
    }
    signal(SIGHUP, SIG_IGN);
    if (signal(SIGUSR1, stop) == SIG_ERR || setsid() < 0)
        fail("session");
    int master, slave;
    struct termios attr;
    if (openpty(&master, &slave, NULL, NULL, NULL) || ioctl(slave, TIOCSCTTY, 0) ||
        tcgetattr(slave, &attr))
        fail("openpty");
    cfmakeraw(&attr);
    if (tcsetattr(slave, TCSANOW, &attr))
        fail("tcsetattr");
    if (argc == 3 && !strcmp(argv[1], "download")) {
        // Timestamp completion in the child. A later parent wait can otherwise
        // make a short transfer appear to span the entire latency measurement.
        int timing[2];
        if (pipe(timing))
            fail("download timing");
        pid_t transfer = fork();
        if (transfer < 0)
            fail("download fork");
        if (!transfer) {
            close(timing[0]);
            int64_t interval[2] = {now(), 0};
            pid_t fetch = fork();
            if (!fetch) {
                execl("/bin/httpget", "httpget", "-o", "/home/scheduler.iso", argv[2], (char*)NULL);
                _exit(127);
            }
            int status;
            if (fetch < 0 || waitpid(fetch, &status, 0) != fetch || status)
                _exit(1);
            interval[1] = now();
            _exit(write(timing[1], interval, sizeof(interval)) != sizeof(interval));
        }
        close(timing[1]);
        int64_t start = now(), interval[2];
        run(120, 2, master, slave, 0, 0);
        int64_t end = now();
        int status;
        if (waitpid(transfer, &status, 0) != transfer || status ||
            read(timing[0], interval, sizeof(interval)) != sizeof(interval))
            fail("download completion");
        int64_t first = start > interval[0] ? start : interval[0];
        int64_t last = end < interval[1] ? end : interval[1];
        if (last <= first)
            return 2;
        printf("sched-download duration_us=%lld overlap_us=%lld\n",
               (long long)(interval[1] - interval[0]) / 1000, (long long)(last - first) / 1000);
        close(timing[0]);
        return 0;
    }
    int frames[2];
    if (pipe(frames))
        fail("frame triggers");
    for (unsigned hz = 60; hz <= 120; hz *= 2) {
        for (unsigned i = 0; i < 4; ++i)
            run(hz, (unsigned[]){0, 2, 6, 6}[i], master, slave, i == 3, 0);
        run(hz, 6, frames[1], frames[0], 0, 1);
    }
    return 0;
}

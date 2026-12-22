// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/hardware_info.h>
#include <tunix.h>
#include <tunix/sysctl.h>
#include <tunix/process_info.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <poll.h>

namespace {
constexpr unsigned limit = 4096;

struct Row {
    tunix_process_info_v2 info;
    uint64_t permille;
    bool measured;
    uint64_t paged;
};

Row rows[limit], previous[limit];
unsigned count, previous_count;
bool interactive = false, memory_sort = false;
volatile sig_atomic_t interrupted = 0;

void signal_event(int signal) {
    interrupted = signal;
}

struct Terminal {
    termios saved{};
    bool active = false;

    bool enter() {
        if (tcgetpgrp(0) != getpgrp() || tcgetattr(0, &saved))
            return false;
        auto raw = saved;
        raw.c_lflag &= ~(ICANON | ECHO);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(0, TCSANOW, &raw))
            return false;
        active = true;
        printf("\033[?1049h\033[?25l");
        fflush(stdout);
        return true;
    }

    void leave() {
        if (!active)
            return;
        printf("\033[?25h\033[?1049l");
        fflush(stdout);
        tcsetattr(0, TCSANOW, &saved);
        active = false;
    }

    ~Terminal() {
        leave();
    }
};

bool snapshot() {
    struct tunix_process_query_v4 query{};
    query.version = 4;
    query.bytes = sizeof(query);
    count = 0;
    do {
        if (tunix_process_query_v4(&query)) {
            perror("process query");
            return false;
        }
        for (unsigned i = 0; i < query.count; ++i) {
            if (count == limit) {
                fprintf(stderr, "process snapshot exceeds 4096 records\n");
                return false;
            }
            rows[count++] = {query.records[i].base.base, 0, false, query.records[i].paged_bytes};
        }
    } while (query.count);
    return true;
}

void output(int pid) {
    puts("  PID  PPID   UID STATE     CPU%    RSS-KiB  PAGED-KiB COMMAND");
    unsigned shown = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto& r = rows[i];
        auto& p = r.info.base;
        if (pid && p.pid != pid)
            continue;
        if (interactive && shown++ == 21)
            break;
        // Executable basenames are untrusted bytes. Never emit terminal controls.
        char name[TU_PROCESS_INFO_NAME];
        unsigned n = 0;
        for (; n + 1 < sizeof(name) && p.name[n]; ++n)
            name[n] = p.name[n] >= 32 && p.name[n] <= 126 ? p.name[n] : '?';
        name[n] = 0;
        if (interactive)
            name[20] = 0;
        const char* state = p.state == TU_PROCESS_ZOMBIE    ? "zombie"
                            : p.state == TU_PROCESS_STOPPED ? "stop"
                            : p.state == TU_PROCESS_EXITING ? "exit"
                                                            : "live";
        char cpu[32] = "-", rss[32] = "-", paged[32] = "-";
        if (r.measured)
            snprintf(cpu, sizeof(cpu), "%llu.%llu", (unsigned long long)(r.permille / 10),
                     (unsigned long long)(r.permille % 10));
        if (p.valid & TU_PROCESS_RSS_VALID)
            snprintf(rss, sizeof(rss), "%llu", (unsigned long long)(r.info.resident_bytes / 1024));
        if (p.valid & TU_PROCESS_PAGED_VALID)
            snprintf(paged, sizeof(paged), "%llu", (unsigned long long)(r.paged / 1024));
        printf("%5d %5d %5u %-6s %8s %10s %10s %s\n", p.pid, p.ppid, p.euid, state, cpu, rss, paged,
               (p.valid & TU_PROCESS_NAME_VALID) ? name : "-");
    }
}

void pool_summary() {
    const char* names[] = {"vm.compress.pool_used", "vm.compress.logical_bytes",
                           "vm.compress.net_bytes"};
    uint64_t values[3]{};
    for (unsigned i = 0; i < 3; ++i) {
        tunix_sysctl_request r{};
        r.version = TUNIX_SYSCTL_VERSION;
        r.bytes = sizeof(r);
        r.operation = TU_SYSCTL_READ;
        strcpy(r.name, names[i]);
        if (tunix_sysctl(&r))
            return;
        values[i] = r.value / 1024;
    }
    printf("compressed: %llu KiB RAM, %llu KiB logical, %llu KiB net saved\n",
           (unsigned long long)values[0], (unsigned long long)values[1],
           (unsigned long long)values[2]);
}

bool number(const char* text, unsigned& out) {
    if (!*text)
        return false;
    out = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9' || out > 100000)
            return false;
        out = out * 10 + *text - '0';
    }
    return out > 0 && out <= 1000000;
}

int identity(const void* a, const void* b) {
    const auto x = static_cast<const Row*>(a)->info.base.incarnation;
    const auto y = static_cast<const Row*>(b)->info.base.incarnation;
    return (x > y) - (x < y);
}

int rank(const void* a, const void* b) {
    const auto& x = *static_cast<const Row*>(a);
    const auto& y = *static_cast<const Row*>(b);
    if (memory_sort) {
        const bool a = x.info.base.valid & TU_PROCESS_RSS_VALID,
                   b = y.info.base.valid & TU_PROCESS_RSS_VALID;
        if (a != b)
            return a ? -1 : 1;
        if (a && x.info.resident_bytes != y.info.resident_bytes)
            return x.info.resident_bytes > y.info.resident_bytes ? -1 : 1;
    }
    if (x.measured != y.measured)
        return x.measured ? -1 : 1;
    if (x.permille != y.permille)
        return x.permille > y.permille ? -1 : 1;
    return (x.info.base.pid > y.info.base.pid) - (x.info.base.pid < y.info.base.pid);
}
}

int posix_ps(int, char**);
int user_admin_main(int, char**);
int account_switch_main(int, char**, bool);
int mount_main(int, char**);
int df_main(int, char**);
int fsck_main(int, char**);

int kernel_log_main(int, char**);
int displayctl_main(int, char**);
int sntp_main(int, char**);
int network_config_main(int, char**);
int network_admin_main(int, char**);
int httpget_main(int, char**);
int ptyrun_main(int, char**);
int resolve_main(int, char**);
int netcat_main(int, char**);
int fsbench_main(int, char**);
int sysctl_main(int, char**);
int hardware_main(int, char**, unsigned);

int workload_main(int, char**);
int confine_main(int, char**);

extern "C" int main(int argc, char** argv) {
    const char* name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    if (!strcmp(name, "su") || !strcmp(name, "sudo"))
        return account_switch_main(argc, argv, !strcmp(name, "sudo"));
    if (!strcmp(name, "userctl") || !strcmp(name, "passwd") || !strcmp(name, "who") ||
        !strcmp(name, "users") || !strcmp(name, "useradd") || !strcmp(name, "usermod") ||
        !strcmp(name, "userdel") || !strcmp(name, "groupadd") || !strcmp(name, "groupmod") ||
        !strcmp(name, "groupdel"))
        return user_admin_main(argc, argv);
    if (!strcmp(name, "mount") || !strcmp(name, "umount"))
        return mount_main(argc, argv);
    if (!strcmp(name, "df"))
        return df_main(argc, argv);
    if (!strcmp(name, "fsck"))
        return fsck_main(argc, argv);
    if (!strcmp(name, "ip") || !strcmp(name, "ifup") || !strcmp(name, "ifdown"))
        return network_admin_main(argc, argv);
    if (!strcmp(name, "resolve"))
        return resolve_main(argc, argv);
    if (!strcmp(name, "sysctl"))
        return sysctl_main(argc, argv);
    if (!strcmp(name, "fsbench"))
        return fsbench_main(argc, argv);
    if (!strcmp(name, "netcat"))
        return netcat_main(argc, argv);
    if (!strcmp(name, "ptyrun"))
        return ptyrun_main(argc, argv);
    if (!strcmp(name, "httpget"))
        return httpget_main(argc, argv);
    if (!strcmp(name, "ifquery"))
        return network_config_main(argc, argv);
    if (!strcmp(name, "lscpu") || !strcmp(name, "lspci"))
        return hardware_main(argc, argv,
                             !strcmp(name, "lscpu") ? TU_HARDWARE_CPU : TU_HARDWARE_PCI);
    if (!strcmp(name, "lsusb"))
        return hardware_main(argc, argv, TU_HARDWARE_USB);
    if (!strcmp(name, "lsblk"))
        return hardware_main(argc, argv, TU_HARDWARE_BLOCK);
    if (!strcmp(name, "sntp"))
        return sntp_main(argc, argv);
    if (!strcmp(name, "confine"))
        return confine_main(argc, argv);
    if (!strcmp(name, "workload"))
        return workload_main(argc, argv);
    if (!strcmp(name, "displayctl"))
        return displayctl_main(argc, argv);
    if (!strcmp(name, "dmesg"))
        return kernel_log_main(argc, argv);
    if (!strcmp(name, "clear")) {
        if (argc != 1) {
            fputs("usage: clear\n", stderr);
            return 2;
        }
        // Home and erase the visible display, preserving saved lines.
        return fputs("\033[H\033[2J", stdout) == EOF || fflush(stdout) != 0;
    }
    const bool top = !strcmp(name, "top");
    if (!top)
        return posix_ps(argc, argv);
    unsigned iterations = 1, delay = 1, pid = 0;
    bool batch = false, specified = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-b")) {
            batch = true;
            continue;
        }
        if (!strcmp(argv[i], "-n"))
            specified = true;
        unsigned* value = !strcmp(argv[i], "-p")   ? &pid
                          : !strcmp(argv[i], "-n") ? &iterations
                          : !strcmp(argv[i], "-d") ? &delay
                                                   : nullptr;
        if (!value || ++i == argc || !number(argv[i], *value) || delay > 3600) {
            fprintf(stderr, "usage: top [-b] [-n samples] [-d seconds] [-p PID]\n");
            return 2;
        }
    }
    interactive = !batch && isatty(0) && isatty(1);
    Terminal terminal;
    if (interactive) {
        struct sigaction action{};
        action.sa_handler = signal_event;
        const int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGTSTP};
        for (int signal : signals)
            if (sigaction(signal, &action, nullptr))
                return 1;
        if (!terminal.enter()) {
            perror("top terminal");
            return 1;
        }
        if (!specified)
            iterations = UINT32_MAX;
        printf("\033[H\033[2Jtop: sampling; q quit, space refresh, P CPU, M memory\n");
        fflush(stdout);
    }
    if (!snapshot())
        return 1;
    for (unsigned sample = 0; sample < iterations; ++sample) {
        previous_count = count;
        memcpy(previous, rows, count * sizeof(Row));
        qsort(previous, previous_count, sizeof(Row), identity);
        if (interactive) {
            pollfd input{0, POLLIN, 0};
            auto ready = interrupted ? -1 : poll(&input, 1, int(delay * 1000));
            const int wait_error = errno;
            if (interrupted == SIGTSTP) {
                terminal.leave();
                interrupted = 0;
                signal(SIGTSTP, SIG_DFL);
                raise(SIGTSTP);
                struct sigaction resume_action{};
                resume_action.sa_handler = signal_event;
                sigaction(SIGTSTP, &resume_action, nullptr);
                if (!terminal.enter())
                    return 1;
                ready = 0;
            } else if (interrupted)
                return 128 + interrupted;
            if (ready < 0 && wait_error != EINTR)
                return 1;
            if (input.revents & (POLLHUP | POLLERR | POLLNVAL))
                return 0;
            if (input.revents & POLLIN) {
                char key;
                if (read(0, &key, 1) == 1) {
                    if (key == 'q' || key == 'Q')
                        return 0;
                    if (key == 'm' || key == 'M')
                        memory_sort = true;
                    if (key == 'p' || key == 'P')
                        memory_sort = false;
                }
            }
        }
        timespec remaining{interactive ? 0 : delay, 0};
        while (nanosleep(&remaining, &remaining))
            if (errno != EINTR) {
                perror("sleep");
                return 1;
            }
        if (!snapshot())
            return 1;
        unsigned cursor = 0; // Both snapshots are incarnation ordered: linear merge.
        for (unsigned i = 0; i < count; ++i) {
            auto& now = rows[i];
            while (cursor < previous_count &&
                   previous[cursor].info.base.incarnation < now.info.base.incarnation)
                ++cursor;
            for (unsigned j = cursor; j < previous_count; ++j) {
                const auto& old = previous[j].info;
                if (now.info.base.incarnation != old.base.incarnation)
                    break;
                if (!(now.info.base.valid & old.base.valid & TU_PROCESS_CPU_VALID))
                    break;
                const auto elapsed = now.info.base.sampled_ns - old.base.sampled_ns;
                const auto a = now.info.user_ns + now.info.kernel_ns,
                           b = old.user_ns + old.kernel_ns;
                if (now.info.base.sampled_ns > old.base.sampled_ns && a >= b &&
                    a - b <= UINT64_MAX / 1000) {
                    now.permille = (a - b) * 1000 / elapsed;
                    now.measured = true;
                }
                break;
            }
        }
        qsort(rows, count, sizeof(Row), rank);
        if (interactive)
            printf("\033[H\033[2J");
        printf("top: sample %u (100%% = one CPU; IRQ excluded)%s\n", sample + 1,
               interactive ? " q quit P/M sort" : "");
        pool_summary();
        output(pid);
        if (fflush(stdout))
            return 1;
    }
    return 0;
}

#include <tunix.h>
#include <tunix/process_info.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
constexpr unsigned limit = 4096;

struct Row {
    tunix_process_info_v2 info;
    uint64_t permille;
    bool measured;
};

Row rows[limit], previous[limit];
unsigned count, previous_count;

bool snapshot() {
    struct tunix_process_query_v2 query{};
    query.version = 2;
    query.bytes = sizeof(query);
    count = 0;
    do {
        if (tunix_process_query_v2(&query)) {
            perror("process query");
            return false;
        }
        for (unsigned i = 0; i < query.count; ++i) {
            if (count == limit) {
                fprintf(stderr, "process snapshot exceeds 4096 records\n");
                return false;
            }
            rows[count++] = {query.records[i], 0, false};
        }
    } while (query.count);
    return true;
}

void output(bool top, int pid) {
    puts(top ? "  PID  PPID   UID STATE     CPU%    RSS-KiB COMMAND"
             : "  PID  PPID   UID STATE   CPU-ms    RSS-KiB COMMAND");
    for (unsigned i = 0; i < count; ++i) {
        auto& r = rows[i];
        auto& p = r.info.base;
        if (pid && p.pid != pid)
            continue;
        // Executable basenames are untrusted bytes. Never emit terminal controls.
        char name[TU_PROCESS_INFO_NAME];
        unsigned n = 0;
        for (; n + 1 < sizeof(name) && p.name[n]; ++n)
            name[n] = p.name[n] >= 32 && p.name[n] <= 126 ? p.name[n] : '?';
        name[n] = 0;
        const char* state = p.state == TU_PROCESS_ZOMBIE    ? "zombie"
                            : p.state == TU_PROCESS_STOPPED ? "stop"
                            : p.state == TU_PROCESS_EXITING ? "exit"
                                                            : "live";
        char cpu[32] = "-", rss[32] = "-";
        if (top && r.measured)
            snprintf(cpu, sizeof(cpu), "%llu.%llu", (unsigned long long)(r.permille / 10),
                     (unsigned long long)(r.permille % 10));
        if (!top && (p.valid & TU_PROCESS_CPU_VALID))
            snprintf(cpu, sizeof(cpu), "%llu",
                     (unsigned long long)((r.info.user_ns + r.info.kernel_ns) / 1000000));
        if (p.valid & TU_PROCESS_RSS_VALID)
            snprintf(rss, sizeof(rss), "%llu", (unsigned long long)(r.info.resident_bytes / 1024));
        printf("%5d %5d %5u %-6s %8s %10s %s\n", p.pid, p.ppid, p.euid, state, cpu, rss,
               (p.valid & TU_PROCESS_NAME_VALID) ? name : "-");
    }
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
    if (x.measured != y.measured)
        return x.measured ? -1 : 1;
    if (x.permille != y.permille)
        return x.permille > y.permille ? -1 : 1;
    return (x.info.base.pid > y.info.base.pid) - (x.info.base.pid < y.info.base.pid);
}
}

extern "C" int main(int argc, char** argv) {
    const char* name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    const bool top = !strcmp(name, "top");
    unsigned iterations = 1, delay = 1, pid = 0;
    for (int i = 1; i < argc; ++i) {
        if ((!top && (!strcmp(argv[i], "-A") || !strcmp(argv[i], "-e"))) ||
            (top && !strcmp(argv[i], "-b")))
            continue;
        unsigned* value = !strcmp(argv[i], "-p")          ? &pid
                          : top && !strcmp(argv[i], "-n") ? &iterations
                          : top && !strcmp(argv[i], "-d") ? &delay
                                                          : nullptr;
        if (!value || ++i == argc || !number(argv[i], *value) || delay > 3600) {
            fprintf(stderr,
                    "usage: ps [-A|-e] [-p PID] | top [-b] [-n samples] [-d seconds] [-p PID]\n");
            return 2;
        }
    }
    if (!snapshot())
        return 1;
    if (!top) {
        output(false, pid);
        return fflush(stdout) ? 1 : 0;
    }
    for (unsigned sample = 0; sample < iterations; ++sample) {
        previous_count = count;
        memcpy(previous, rows, count * sizeof(Row));
        qsort(previous, previous_count, sizeof(Row), identity);
        timespec remaining{delay, 0};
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
        printf("top: sample %u (100%% = one CPU; IRQ excluded)\n", sample + 1);
        output(true, pid);
        if (fflush(stdout))
            return 1;
    }
    return 0;
}

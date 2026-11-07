// Storage-only sequential benchmark. Uses exclusive creation and validates every
// byte; reported write time includes fsync. Never overwrites an existing file.
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#ifndef FSBENCH_STANDALONE
#include <tunix/sysctl.h>
#include <tunix.h>
#endif

namespace {
uint64_t now(clockid_t clock = CLOCK_MONOTONIC) {
    timespec value{};
    if (clock_gettime(clock, &value)) {
        perror("fsbench: clock");
        exit(1);
    }
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

// Native diagnostic banks are selected outside timed regions. Peer builds use
// exactly the same I/O workload with this optional instrumentation compiled out.
void profile_bank(unsigned bank) {
#ifndef FSBENCH_STANDALONE
    static int enabled = -1;
    tunix_sysctl_request request{};
    request.version = TUNIX_SYSCTL_VERSION;
    request.bytes = sizeof(request);
    strcpy(request.name, "vm.storage_profile");
    if (enabled < 0) {
        request.operation = TU_SYSCTL_READ;
        enabled = !tunix_sysctl(&request) && request.value != 0;
    }
    if (enabled) {
        request.flags = 0; // READ returns descriptive flags, not request flags.
        request.generation = 0;
        request.operation = TU_SYSCTL_WRITE;
        request.value = bank;
        if (tunix_sysctl(&request)) {
            perror("fsbench: profile bank");
            exit(1);
        }
    }
#else
    (void)bank;
#endif
}

struct Usage {
    rusage value{};

    Usage() {
        if (getrusage(RUSAGE_SELF, &value)) {
            perror("fsbench: getrusage");
            exit(1);
        }
    }

    void report(const char* operation, unsigned phase) const {
        Usage end;
        auto ns = [](timeval t) {
            return uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_usec) * 1000;
        };
        printf("fsbench_cpu operation=%s phase=%u user_ns=%llu system_ns=%llu\n", operation, phase,
               (unsigned long long)(ns(end.value.ru_utime) - ns(value.ru_utime)),
               (unsigned long long)(ns(end.value.ru_stime) - ns(value.ru_stime)));
    }
};

uint8_t pattern(uint64_t offset) {
    return uint8_t(offset ^ (offset >> 8) ^ (offset >> 20));
}

bool transfer(int fd, uint8_t* buffer, size_t bytes, bool writing) {
    while (bytes) {
        const auto done = writing ? write(fd, buffer, bytes) : read(fd, buffer, bytes);
        if (done < 0 && errno == EINTR)
            continue;
        if (done <= 0) {
            if (done < 0)
                perror(writing ? "fsbench: write" : "fsbench: read");
            else
                fputs("fsbench: unexpected zero-length transfer\n", stderr);
            return false;
        }
        buffer += done;
        bytes -= size_t(done);
    }
    return true;
}
}

int fsbench_main(int argc, char** argv);

namespace {
// A shared start gate excludes fork/setup from the measured workload. Each child
// owns a distinct exclusive-create file; this measures the complete mixed
// create/fsync/two-verify/parent-sync workload, not pure write bandwidth.
int parallel_benchmark(char** argv) {
    char* end = nullptr;
    errno = 0;
    const auto streams_value = strtoul(argv[4], &end, 10);
    if (errno || !*argv[4] || *end || streams_value < 1 || streams_value > 4)
        return 2;
    const unsigned streams = unsigned(streams_value);
    int ready[2], gate[2];
    if (pipe(ready))
        return 1;
    if (pipe(gate)) {
        close(ready[0]);
        close(ready[1]);
        return 1;
    }
    pid_t children[4]{};
    unsigned started = 0;
    fflush(nullptr);
    for (; started < streams; ++started) {
        const pid_t child = fork();
        if (child < 0)
            break;
        if (!child) {
            close(ready[0]);
            close(gate[1]);
            uint8_t token = 1;
            bool okay = transfer(ready[1], &token, 1, true);
            close(ready[1]);
            okay = okay && transfer(gate[0], &token, 1, false);
            close(gate[0]);
            char path[4096];
            const auto length = snprintf(path, sizeof(path), "%s.%u", argv[1], started);
            okay = okay && length > 0 && size_t(length) < sizeof(path);
            char* arguments[]{argv[0], path, argv[2], nullptr};
            const int result = okay ? fsbench_main(3, arguments) : 1;
            fflush(nullptr);
            _exit(result);
        }
        children[started] = child;
    }
    close(ready[1]);
    close(gate[0]);
    uint8_t tokens[4]{1, 1, 1, 1};
    bool okay = started == streams && transfer(ready[0], tokens, started, false);
    close(ready[0]);
    const auto start = now();
    // Closing the gate on setup failure releases all surviving children with
    // EOF. Never leave a child blocked if fork or readiness failed.
    if (okay)
        okay = transfer(gate[1], tokens, started, true);
    close(gate[1]);
    for (unsigned i = 0; i < started; ++i) {
        int status = 0;
        pid_t result;
        do {
            result = waitpid(children[i], &status, 0);
        } while (result < 0 && errno == EINTR);
        okay &= result == children[i] && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    if (!okay) {
        fputs("fsbench: parallel workload failed\n", stderr);
        return 1;
    }
    printf("fsbench_parallel streams=%u per_stream_mib=%s mixed_ns=%llu\n", streams, argv[2],
           (unsigned long long)(now() - start));
    puts("fsbench_parallel: verified");
    return 0;
}
}

int fsbench_main(int argc, char** argv) {
    if (argc == 5 && !strcmp(argv[3], "parallel"))
        return parallel_benchmark(argv);
    if (argc != 3 && !(argc == 4 && (!strcmp(argv[3], "overwrite") || !strcmp(argv[3], "remove") ||
                                     !strcmp(argv[3], "orphan") || !strcmp(argv[3], "truncate") ||
                                     !strcmp(argv[3], "crash") || !strcmp(argv[3], "read") ||
                                     !strcmp(argv[3], "profile")))) {
        fputs(
            "usage: fsbench NEW_FILE MiB (1..4096) [overwrite|remove|orphan|truncate|read|profile|crash|parallel N]\n",
            stderr);
        return 2;
    }
    char* end;
    errno = 0;
    const auto mib = strtoul(argv[2], &end, 10);
    if (errno || !*argv[2] || *end || mib < 1 || mib > 4096)
        return 2;
    const uint64_t bytes = uint64_t(mib) << 20;
    constexpr size_t chunk = 65536;
    auto* buffer = static_cast<uint8_t*>(malloc(chunk));
    if (!buffer)
        return 1;
    const bool reading = argc == 4 && !strcmp(argv[3], "read");
    const int fd = open(argv[1], reading ? O_RDONLY : O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
        perror("fsbench: create");
        free(buffer);
        return 1;
    }
    // Deliberately omit all sync/close operations. The VM fixture stops us at
    // the marker and inspects recovery independently; never use on valuable data.
    if (argc == 4 && !strcmp(argv[3], "crash")) {
        for (uint64_t offset = 0; offset < bytes; offset += chunk) {
            for (size_t i = 0; i < chunk; ++i)
                buffer[i] = pattern(offset + i);
            if (!transfer(fd, buffer, chunk, true))
                return 1;
        }
        puts("fsbench: unsynchronized crash point");
        fflush(stdout);
        for (;;)
            pause();
    }
    const bool profiling = argc == 4 && !strcmp(argv[3], "profile");
    bool okay = true;
    for (unsigned phase = 0;
         phase < (profiling || (argc == 4 && !strcmp(argv[3], "overwrite")) ? 2u : 1u) && okay;
         ++phase) {
        if (lseek(fd, 0, SEEK_SET) != 0) {
            okay = false;
            break;
        }
        if (!reading) {
            if (profiling)
                profile_bank(phase ? 5 : 2);
            Usage usage;
            const auto cpu_start = now(CLOCK_PROCESS_CPUTIME_ID);
            const auto start = now();
            for (uint64_t offset = 0; offset < bytes && okay; offset += chunk) {
                for (size_t i = 0; i < chunk; ++i)
                    buffer[i] = pattern(offset + i) ^ (phase ? 0x5a : 0);
                okay = transfer(fd, buffer, chunk, true);
            }
            const auto written = now();
            if (okay && fsync(fd)) {
                perror("fsbench: fsync");
                okay = false;
            }
            const auto durable = now();
            const auto cpu_durable = now(CLOCK_PROCESS_CPUTIME_ID) - cpu_start;
            if (okay)
                printf(
                    "fsbench bytes=%llu write_ns=%llu fsync_ns=%llu durable_ns=%llu cpu_ns=%llu\n",
                    (unsigned long long)bytes, (unsigned long long)(written - start),
                    (unsigned long long)(durable - written), (unsigned long long)(durable - start),
                    (unsigned long long)cpu_durable);
            if (profiling)
                usage.report(phase ? "overwrite" : "create", phase);
        }
        // Consecutive reads are labelled passes, not 'cold/warm': cache residency
        // depends on capacity and competing activity, and this tool cannot evict it.
        for (unsigned pass = 1; pass <= (profiling ? 3u : 2u) && okay; ++pass) {
            okay = lseek(fd, 0, SEEK_SET) == 0;
            if (profiling)
                profile_bank(phase ? (pass == 3 ? 7 : 6) : (pass == 3 ? 4 : 3));
            Usage usage;
            const auto cpu_before = now(CLOCK_PROCESS_CPUTIME_ID);
            const auto before = now();
            for (uint64_t offset = 0; offset < bytes && okay; offset += chunk) {
                okay = transfer(fd, buffer, chunk, false);
                for (size_t i = 0; i < chunk && okay && pass <= 2; ++i)
                    okay = buffer[i] == (pattern(offset + i) ^ (phase ? 0x5a : 0));
            }
            const auto elapsed = now() - before;
            const auto cpu = now(CLOCK_PROCESS_CPUTIME_ID) - cpu_before;
            if (okay && pass <= 2)
                printf("fsbench pass=%u bytes=%llu read_verify_ns=%llu cpu_ns=%llu\n", pass,
                       (unsigned long long)bytes, (unsigned long long)elapsed,
                       (unsigned long long)cpu);
            if (okay && pass == 3)
                printf("fsbench pass=3 bytes=%llu read_only_ns=%llu cpu_ns=%llu\n",
                       (unsigned long long)bytes, (unsigned long long)elapsed,
                       (unsigned long long)cpu);
            if (profiling)
                usage.report(pass <= 2 ? "read_verify" : "read_only", phase);
        }
    }
    if (profiling)
        profile_bank(1);
    if (okay && argc == 4 && !strcmp(argv[3], "orphan")) {
        const auto start = now();
        okay = unlink(argv[1]) == 0;
        printf("fsbench bytes=%llu open_unlink_ns=%llu\n", (unsigned long long)bytes,
               (unsigned long long)(now() - start));
    }
    if (okay && argc == 4 && !strcmp(argv[3], "truncate")) {
        const auto start = now();
        okay = ftruncate(fd, 0) == 0;
        printf("fsbench bytes=%llu truncate_ns=%llu\n", (unsigned long long)bytes,
               (unsigned long long)(now() - start));
    }
    // Truncate timing measures the operation; persistence is a separate boundary.
    if (okay && argc == 4 && !strcmp(argv[3], "truncate") && fsync(fd))
        okay = false;
    const auto closing = now();
    if (close(fd))
        okay = false;
    if (okay && argc == 4 && !strcmp(argv[3], "orphan"))
        printf("fsbench bytes=%llu final_close_ns=%llu\n", (unsigned long long)bytes,
               (unsigned long long)(now() - closing));
    free(buffer);
    if (!okay) {
        fputs("fsbench: I/O or content verification failed\n", stderr);
        return 1;
    }
    if (argc == 4 && !strcmp(argv[3], "remove")) {
        const auto start = now();
        if (unlink(argv[1])) {
            perror("fsbench: unlink");
            return 1;
        }
        printf("fsbench bytes=%llu unlink_ns=%llu\n", (unsigned long long)bytes,
               (unsigned long long)(now() - start));
    }
    if (!reading) {
        // A file fsync does not promise that its name (or removal) is persistent.
        // Keep this separate from the reported file-operation timings.
        char* parent = strdup(argv[1]);
        if (!parent)
            return 1;
        char* slash = strrchr(parent, '/');
        if (slash)
            slash[slash == parent ? 1 : 0] = 0;
        const int directory = open(slash ? parent : ".", O_RDONLY | O_DIRECTORY);
        free(parent);
        if (directory < 0)
            return 1;
        const int result = fsync(directory);
        const int closed = close(directory);
        if (result || closed) {
            perror("fsbench: parent sync");
            return 1;
        }
    }
    puts("fsbench: verified");
    return 0;
}
#ifdef FSBENCH_STANDALONE
int main(int argc, char** argv) {
    return fsbench_main(argc, argv);
}
#endif

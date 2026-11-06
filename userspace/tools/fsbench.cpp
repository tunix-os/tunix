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

namespace {
uint64_t now(clockid_t clock = CLOCK_MONOTONIC) {
    timespec value{};
    if (clock_gettime(clock, &value)) {
        perror("fsbench: clock");
        exit(1);
    }
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

uint8_t pattern(uint64_t offset) {
    return uint8_t(offset ^ (offset >> 8) ^ (offset >> 20));
}

bool transfer(int fd, uint8_t* buffer, size_t bytes, bool writing) {
    while (bytes) {
        const auto done = writing ? write(fd, buffer, bytes) : read(fd, buffer, bytes);
        if (done < 0 && errno == EINTR)
            continue;
        if (done <= 0)
            return false;
        buffer += done;
        bytes -= size_t(done);
    }
    return true;
}
}

int fsbench_main(int argc, char** argv) {
    if (argc != 3 && !(argc == 4 && (!strcmp(argv[3], "overwrite") || !strcmp(argv[3], "remove") ||
                                     !strcmp(argv[3], "orphan") || !strcmp(argv[3], "truncate") ||
                                     !strcmp(argv[3], "read")))) {
        fputs("usage: fsbench NEW_FILE MiB (1..4096) [overwrite|remove|orphan|truncate|read]\n",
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
    bool okay = true;
    for (unsigned phase = 0; phase < (argc == 4 && !strcmp(argv[3], "overwrite") ? 2u : 1u) && okay;
         ++phase) {
        if (lseek(fd, 0, SEEK_SET) != 0) {
            okay = false;
            break;
        }
        if (!reading) {
            const auto cpu_start = now(CLOCK_PROCESS_CPUTIME_ID);
            const auto start = now();
            for (uint64_t offset = 0; offset < bytes && okay; offset += chunk) {
                for (size_t i = 0; i < chunk; ++i)
                    buffer[i] = pattern(offset + i) ^ (phase ? 0x5a : 0);
                okay = transfer(fd, buffer, chunk, true);
            }
            const auto written = now();
            if (okay)
                okay = fsync(fd) == 0;
            const auto durable = now();
            const auto cpu_durable = now(CLOCK_PROCESS_CPUTIME_ID) - cpu_start;
            if (okay)
                printf(
                    "fsbench bytes=%llu write_ns=%llu fsync_ns=%llu durable_ns=%llu cpu_ns=%llu\n",
                    (unsigned long long)bytes, (unsigned long long)(written - start),
                    (unsigned long long)(durable - written), (unsigned long long)(durable - start),
                    (unsigned long long)cpu_durable);
        }
        // Consecutive reads are labelled passes, not 'cold/warm': cache residency
        // depends on capacity and competing activity, and this tool cannot evict it.
        for (unsigned pass = 1; pass <= 2 && okay; ++pass) {
            okay = lseek(fd, 0, SEEK_SET) == 0;
            const auto cpu_before = now(CLOCK_PROCESS_CPUTIME_ID);
            const auto before = now();
            for (uint64_t offset = 0; offset < bytes && okay; offset += chunk) {
                okay = transfer(fd, buffer, chunk, false);
                for (size_t i = 0; i < chunk && okay; ++i)
                    okay = buffer[i] == (pattern(offset + i) ^ (phase ? 0x5a : 0));
            }
            const auto elapsed = now() - before;
            const auto cpu = now(CLOCK_PROCESS_CPUTIME_ID) - cpu_before;
            if (okay)
                printf("fsbench pass=%u bytes=%llu read_verify_ns=%llu cpu_ns=%llu\n", pass,
                       (unsigned long long)bytes, (unsigned long long)elapsed,
                       (unsigned long long)cpu);
        }
    }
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
    puts("fsbench: verified");
    return 0;
}
#ifdef FSBENCH_STANDALONE
int main(int argc, char** argv) {
    return fsbench_main(argc, argv);
}
#endif

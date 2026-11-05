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
uint64_t now() {
    timespec value{};
    clock_gettime(CLOCK_MONOTONIC, &value);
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
    if (argc != 3 && !(argc == 4 && !strcmp(argv[3], "overwrite"))) {
        fputs("usage: fsbench NEW_FILE MiB (1..4096) [overwrite]\n", stderr);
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
    const int fd = open(argv[1], O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
        perror("fsbench: create");
        free(buffer);
        return 1;
    }
    bool okay = true;
    for (unsigned phase = 0; phase < (argc == 4 ? 2u : 1u) && okay; ++phase) {
        if (lseek(fd, 0, SEEK_SET) != 0) {
            okay = false;
            break;
        }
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
        if (okay)
            printf("fsbench bytes=%llu write_ns=%llu fsync_ns=%llu durable_ns=%llu\n",
                   (unsigned long long)bytes, (unsigned long long)(written - start),
                   (unsigned long long)(durable - written), (unsigned long long)(durable - start));
        // Consecutive reads are labelled passes, not 'cold/warm': cache residency
        // depends on capacity and competing activity, and this tool cannot evict it.
        for (unsigned pass = 1; pass <= 2 && okay; ++pass) {
            okay = lseek(fd, 0, SEEK_SET) == 0;
            const auto before = now();
            for (uint64_t offset = 0; offset < bytes && okay; offset += chunk) {
                okay = transfer(fd, buffer, chunk, false);
                for (size_t i = 0; i < chunk && okay; ++i)
                    okay = buffer[i] == (pattern(offset + i) ^ (phase ? 0x5a : 0));
            }
            if (okay)
                printf("fsbench pass=%u bytes=%llu read_verify_ns=%llu\n", pass,
                       (unsigned long long)bytes, (unsigned long long)(now() - before));
        }
    }
    if (close(fd))
        okay = false;
    free(buffer);
    if (!okay) {
        fputs("fsbench: I/O or content verification failed; file retained\n", stderr);
        return 1;
    }
    puts("fsbench: verified");
    return 0;
}
#ifdef FSBENCH_STANDALONE
int main(int argc, char** argv) {
    return fsbench_main(argc, argv);
}
#endif

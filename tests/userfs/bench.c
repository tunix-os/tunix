// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d %s errno=%d\n", __FILE__, __LINE__, #x, errno);            \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static uint64_t now(void) {
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

enum { iterations = 1000 };

struct reader {
    pthread_t id;
    uint64_t start, end;
    uint64_t* times;
    unsigned lane;
};

static pthread_barrier_t line;
static const char* mode;

static void* random_reads(void* arg) {
    struct reader* state = arg;
    int fd = open("bytes", O_RDONLY);
    CHECK(fd >= 0);
    unsigned char* buf = malloc(4096);
    CHECK(buf);
    CHECK(pread(fd, buf, 4096, 0) == 4096 && buf[0] == 1);
    // Exclude thread creation, open, first touch and close from the batch.
    pthread_barrier_wait(&line);
    state->start = now();
    for (unsigned i = 0; i < iterations; ++i) {
        unsigned page = (i * 3001 + state->lane * 103) % 16384;
        uint64_t start = now();
        CHECK(pread(fd, buf, 4096, (off_t)page * 4096) == 4096);
        state->times[i] = now() - start;
        CHECK(buf[0] == 1 + page % 251 && buf[4095] == buf[0]);
    }
    state->end = now();
    free(buf);
    CHECK(!close(fd));
    return NULL;
}

static int compare(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return (x > y) - (x < y);
}

static void concurrent(unsigned workers) {
    size_t count = (size_t)workers * iterations;
    uint64_t* samples = calloc(count, sizeof(*samples));
    struct reader* r = calloc(workers, sizeof(*r));
    CHECK(workers && r && samples && !pthread_barrier_init(&line, NULL, workers));
    uint64_t first = UINT64_MAX, last = 0;
    for (unsigned i = 0; i < workers; ++i) {
        r[i].times = samples + (size_t)i * iterations;
        r[i].lane = i;
        CHECK(!pthread_create(&r[i].id, NULL, random_reads, r + i));
    }
    for (unsigned i = 0; i < workers; ++i) {
        CHECK(!pthread_join(r[i].id, NULL));
        if (r[i].start < first)
            first = r[i].start;
        if (r[i].end > last)
            last = r[i].end;
    }
    CHECK(!pthread_barrier_destroy(&line));
    qsort(samples, count, sizeof(*samples), compare);
    printf("userfs timing mode=%s workers=%u read4k_ns_per_op=%llu p50_ns=%llu p99_ns=%llu\n", mode,
           workers, (unsigned long long)((last - first) / count),
           (unsigned long long)samples[count / 2], (unsigned long long)samples[99 * count / 100]);
    free(samples);
    free(r);
}

// Use a fresh mount for each cold stream. Measure successive small reads
// and page faults separately from a large application read and resident I/O.
static void page_stream(int faults) {
    int fd = open("bytes", O_RDONLY);
    CHECK(fd >= 0);
    struct stat s;
    CHECK(!fstat(fd, &s) && s.st_size > 0);
    const size_t length = s.st_size;
    unsigned char buf[4096];
    unsigned char* map = NULL;
    if (faults) {
        map = mmap(NULL, length, PROT_READ, MAP_PRIVATE, fd, 0);
        CHECK(map != MAP_FAILED);
    }
    uint64_t start = now();
    for (size_t pos = 0; pos < length; pos += sizeof(buf)) {
        size_t count = length - pos < sizeof(buf) ? length - pos : sizeof(buf);
        if (!faults)
            CHECK(read(fd, buf, sizeof(buf)) == (ssize_t)count);
        const unsigned char* bytes = faults ? map + pos : buf;
        CHECK(bytes[0] == 1 + (pos / 4096) % 251 && bytes[count - 1] == bytes[0]);
    }
    printf("userfs timing mode=%s bytes=%zu elapsed_us=%llu\n", faults ? "faults" : "pages", length,
           (unsigned long long)((now() - start) / 1000));
    CHECK(!map || !munmap(map, length));
    CHECK(!close(fd));
}

// Same loopback server and independent verification for each policy. Report
// the fence separately, since delayed writes move part of the work there.
static void write_stream(const char* name, const char* backing, size_t chunk) {
    const size_t length = 16 * 1024 * 1024;
    unsigned char *data = malloc(length), *copy = malloc(length);
    CHECK(data && copy);
    for (size_t i = 0; i < length; ++i)
        data[i] = (unsigned char)(i ^ (i >> 12) ^ (i >> 20));
    int out = open("stream", O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(out >= 0);
    uint64_t begin = now();
    for (size_t pos = 0; pos < length; pos += chunk)
        CHECK(write(out, data + pos, chunk) == (ssize_t)chunk);
    uint64_t written = now();
    CHECK(!fsync(out));
    uint64_t synced = now();
    CHECK(!close(out));
    int dir = open(backing, O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0);
    int in = openat(dir, "stream", O_RDONLY);
    CHECK(in >= 0);
    for (size_t pos = 0; pos < length;) {
        ssize_t n = read(in, copy + pos, length - pos);
        CHECK(n > 0);
        pos += n;
    }
    CHECK(!memcmp(data, copy, length) && !close(in) && !close(dir) && !unlink("stream"));
    printf("userfs timing mode=%s bytes=%zu chunk=%zu write_us=%llu fsync_us=%llu total_us=%llu\n",
           name, length, chunk, (unsigned long long)((written - begin) / 1000),
           (unsigned long long)((synced - written) / 1000),
           (unsigned long long)((synced - begin) / 1000));
    free(copy);
    free(data);
}

int main(int argc, char** argv) {
    CHECK(argc >= 2 && !chdir(argv[1]));
    if (argc == 4 && (!strcmp(argv[2], "through") || !strcmp(argv[2], "writeback"))) {
        write_stream(argv[2], argv[3], 4096);
        write_stream(argv[2], argv[3], 1024 * 1024);
        return 0;
    }
    if (argc > 2 && (!strcmp(argv[2], "pages") || !strcmp(argv[2], "faults"))) {
        page_stream(!strcmp(argv[2], "faults"));
        return 0;
    }
    mode = getenv("UF_DIRECT") ? "direct" : "cached";
    uint64_t start = now();
    struct stat s;
    for (unsigned i = 0; i < 10000; ++i)
        CHECK(!stat("bytes", &s) && s.st_size == 67108901);
    uint64_t stat_ns = (now() - start) / 10000;
    CHECK(!lstat("alias", &s) && S_ISLNK(s.st_mode));
    CHECK(stat("missing", &s) < 0 && errno == ENOENT);
    int fd = open("alias", O_RDONLY);
    CHECK(fd >= 0);
    unsigned char* buf = malloc(1 << 20);
    CHECK(buf);
    for (int pass = 0; pass < 2; ++pass) {
        CHECK(!lseek(fd, 0, SEEK_SET));
        start = now();
        off_t pos = 0;
        for (;;) {
            ssize_t bytes = read(fd, buf, 1 << 20);
            CHECK(bytes >= 0);
            if (!bytes)
                break;
            for (ssize_t i = 0; i < bytes; i += 4096)
                CHECK(buf[i] == 1 + ((pos + i) / 4096) % 251);
            pos += bytes;
        }
        CHECK(pos == 67108901);
        printf("userfs timing mode=%s read%u_us=%llu\n", mode, pass,
               (unsigned long long)((now() - start) / 1000));
    }
    free(buf);
    if (!getenv("UF_DIRECT")) {
        const size_t bytes = 16385 * 4096;
        unsigned char* mapped = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);
        CHECK(mapped != MAP_FAILED);
        CHECK(mapped[0] == 1 && mapped[67108900] == 1 + 16384 % 251 && !mapped[67108901]);
        unsigned char* copy = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        CHECK(copy != MAP_FAILED && copy[4096] == 2);
        copy[4096] = 3;
        CHECK(copy[4096] == 3 && mapped[4096] == 2);
        CHECK(!munmap(copy, bytes) && !munmap(mapped, bytes));
    }
    CHECK(!close(fd));
    if (argc > 2 && !strcmp(argv[2], "sweep")) {
        const unsigned counts[] = {1, 2, 4, 8, 16, 24};
        for (unsigned i = 0; i < sizeof(counts) / sizeof(*counts); ++i)
            concurrent(counts[i]);
    } else {
        concurrent(argc > 2 ? (unsigned)atoi(argv[2]) : 1);
    }
    start = now();
    DIR* dir = opendir(".");
    CHECK(dir);
    unsigned long count = 0;
    while (readdir(dir))
        ++count;
    CHECK(!closedir(dir));
    CHECK(count == (getenv("UF_ROWS") ? strtoul(getenv("UF_ROWS"), NULL, 10) : 10000) + 4);
    printf("userfs timing mode=%s stat_ns=%llu entries=%lu dir_us=%llu\n", mode,
           (unsigned long long)stat_ns, count, (unsigned long long)((now() - start) / 1000));
    puts("userfs reference PASS");
}

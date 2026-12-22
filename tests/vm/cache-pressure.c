// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* The fixture file is installed offline so the first guest read is cold.
 * Check the stored 64-bit offset as well as the byte pattern on every page. */
#include <tunix/sysctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "cache-pressure:%d: %s (errno %d)\n", __LINE__, #expr, errno);         \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static uint64_t setting(const char* name, int write, uint64_t value) {
    struct tunix_sysctl_request r = {0};
    r.version = TUNIX_SYSCTL_VERSION;
    r.bytes = sizeof(r);
    r.operation = write ? TU_SYSCTL_WRITE : TU_SYSCTL_READ;
    strcpy(r.name, name);
    r.value = value;
    CHECK(tunix_sysctl(&r) == 0);
    return r.value;
}

static unsigned char expected[65536], buffer[65536];
static const size_t file_bytes = (size_t)CACHE_PROBE_MIB << 20;

static uint64_t read_file(const char* pass) {
    int fd = open("/var/cache-probe", O_RDONLY);
    CHECK(fd >= 0);
    uint64_t reads = setting("vm.cache_reads", 0, 0);
    for (size_t i = 0; i < file_bytes / sizeof(buffer); ++i) {
        size_t done = 0;
        while (done < sizeof(buffer)) {
            ssize_t n = read(fd, buffer + done, sizeof(buffer) - done);
            CHECK(n > 0);
            done += (size_t)n;
        }
        for (size_t offset = 0; offset < sizeof(buffer); offset += 4096) {
            uint64_t position = i * sizeof(buffer) + offset;
            memcpy(expected + offset, &position, sizeof(position));
        }
        CHECK(!memcmp(buffer, expected, sizeof(buffer)));
    }
    CHECK(read(fd, buffer, 1) == 0 && close(fd) == 0);
    reads = setting("vm.cache_reads", 0, 0) - reads;
    printf("cache-scale %s reads=%llu frames=%llu free=%llu\n", pass, (unsigned long long)reads,
           (unsigned long long)setting("vm.cache_frames", 0, 0),
           (unsigned long long)setting("vm.free_pages", 0, 0));
    fflush(stdout);
    return reads;
}

int main(void) {
    for (size_t i = 0; i < sizeof(expected); ++i)
        expected[i] = (unsigned char)i;
    uint64_t cold = read_file("cold");
    uint64_t warm = read_file("warm");
    CHECK(cold && warm < cold / 100 + 8);
    uint64_t cached = setting("vm.cache_frames", 0, 0);
    CHECK(cached >= file_bytes / 4096);
    uint64_t compression = setting("vm.compress.enabled", 0, 0);
    setting("vm.compress.enabled", 1, 0);
    size_t bytes = setting("vm.physical_pages", 0, 0) * 4096;
    volatile unsigned char* p =
        mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    size_t touched = 0;
    const size_t batch = 8 << 20;
    while (touched + batch <= bytes && setting("vm.cache_frames", 0, 0) > cached * 3 / 4) {
        for (size_t i = 0; i < batch; i += 4096)
            p[touched + i] = 1;
        touched += batch;
        if (setting("vm.free_pages", 0, 0) < setting("vm.cache_free_pages", 0, 0))
            usleep(50000);
    }
    uint64_t after = setting("vm.cache_frames", 0, 0);
    printf("cache-scale pressure anonymous_mib=%zu frames=%llu\n", touched >> 20,
           (unsigned long long)after);
    CHECK(after <= cached * 3 / 4 && munmap((void*)p, bytes) == 0);
    setting("vm.compress.enabled", 1, compression);
    CHECK(read_file("regrow") > warm);
    CHECK(setting("vm.cache_frames", 0, 0) >= cached * 9 / 10);
    puts("VM cache growth, pressure reclaim and regrowth passed");
    return 0;
}

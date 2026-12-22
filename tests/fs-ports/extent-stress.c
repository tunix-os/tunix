// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Test only. Compare the same syscall stream on Linux and Tunix against an
// independent byte model. No filesystem internals or raw device permissions.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static unsigned seed, step, operation;
static size_t offset, count, length;

static void fail(const char* message, unsigned line) {
    fprintf(stderr, "extent-stress:%u seed=%u step=%u op=%u start=%zu n=%zu size=%zu: %s (%s)\n",
            line, seed, step, operation, offset, count, length, message, strerror(errno));
    exit(1);
}

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr))                                                                               \
            fail(#expr, __LINE__);                                                                 \
    } while (0)

static uint64_t now(void) {
    struct timespec ts;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

// Leave an un-fsynced create under sustained concurrent reads. In the VM the
// host cuts power immediately after this test. The next boot must see the
// committed bytes on a data=ordered or data=journal mount with commit=1.
static void periodic(const char* path) {
    static unsigned char bytes[64 * 1024];
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    memset(bytes, 'P', sizeof(bytes));
    CHECK(write(fd, bytes, sizeof(bytes)) == sizeof(bytes));
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    CHECK(cpus > 0);
    long workers = cpus * 2;
    uint64_t end = now() + 3000000000ULL;
    for (long i = 0; i < workers; ++i) {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            do {
                CHECK(pread(fd, bytes, sizeof(bytes), 0) == sizeof(bytes));
                CHECK(bytes[0] == 'P' && bytes[sizeof(bytes) - 1] == 'P');
            } while (now() < end);
            _exit(0);
        }
    }
    for (long i = 0; i < workers; ++i) {
        int status;
        CHECK(waitpid(-1, &status, 0) > 0 && WIFEXITED(status) && !WEXITSTATUS(status));
    }
    CHECK(!close(fd));
    printf("extent-stress: periodic commit under %ld readers\n", workers);
}

static unsigned state;

static unsigned next(void) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

static void verify(const unsigned char* data, const unsigned char* expected, size_t size,
                   size_t at) {
    if (memcmp(data, expected, size)) {
        for (size_t i = 0; i < size; ++i) {
            if (data[i] != expected[i]) {
                fprintf(stderr, "byte %zu observed=0x%x expected=0x%x\n", at + i, (unsigned)data[i],
                        (unsigned)expected[i]);
                fail("data mismatch", __LINE__);
            }
        }
    }
}

static void mixed(const char* path, unsigned steps) {
    enum { span = 1024 * 1024 + 137 };

    unsigned char* expected = calloc(1, span);
    unsigned char* io = malloc(span);
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && expected && io);
    // Keep one alias across every layout change. Touch only bytes below the
    // current EOF, including those newly made visible after growing a hole.
    unsigned char* shared = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(shared != MAP_FAILED);
    for (step = 0; step < steps; ++step) {
        operation = next() % 12;
        offset = next() % span;
        count = 1 + next() % (64 * 1024);
        if (!(next() % 4))
            offset &= ~(size_t)4095;
        if (count > span - offset)
            count = span - offset;
        if (operation < 5) {
            for (size_t i = 0; i < count; ++i)
                io[i] = (unsigned char)next();
            if (operation < 3) {
                CHECK(pwrite(fd, io, count, offset) == (ssize_t)count);
            } else {
                if (offset + count > length)
                    CHECK(!ftruncate(fd, offset + count));
                memcpy(shared + offset, io, count);
                if (operation == 4)
                    CHECK(!msync(shared, offset + count, MS_SYNC));
            }
            memcpy(expected + offset, io, count);
            if (offset + count > length)
                length = offset + count;
        } else if (operation == 5) {
            CHECK(!ftruncate(fd, offset));
            if (offset < length)
                memset(expected + offset, 0, length - offset);
            length = offset;
        } else if (operation < 11) {
            const int flags[] = {0, FALLOC_FL_KEEP_SIZE, FALLOC_FL_ZERO_RANGE,
                                 FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE,
                                 FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE};
            int mode = flags[operation - 6];
            CHECK(!fallocate(fd, mode, offset, count));
            if (mode & (FALLOC_FL_ZERO_RANGE | FALLOC_FL_PUNCH_HOLE))
                memset(expected + offset, 0, count);
            if (!(mode & FALLOC_FL_KEEP_SIZE) && offset + count > length)
                length = offset + count;
        } else {
            CHECK(!fdatasync(fd));
            CHECK(!posix_fadvise(fd, offset, count, POSIX_FADV_DONTNEED));
        }

        struct stat st;
        CHECK(!fstat(fd, &st) && st.st_size == (off_t)length);
        size_t at = 0, n = length;
        if (step % 32 && step + 1 != steps) {
            at = offset > 0 ? offset - 1 : 0;
            n = at < length ? length - at : 0;
            if (n > count + 2)
                n = count + 2;
        }
        CHECK(pread(fd, io, n, at) == (ssize_t)n);
        verify(io, expected + at, n, at);
        verify(shared + at, expected + at, n, at);
    }
    CHECK(!munmap(shared, span));
    CHECK(!fsync(fd) && !close(fd));
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0 && pread(fd, io, span, 0) == (ssize_t)length);
    verify(io, expected, length, 0);
    CHECK(!close(fd));
    free(io);
    free(expected);
    printf("extent-stress: seed=%u steps=%u verified %zu bytes\n", seed, steps, length);
}

// Consume the disposable 300-MiB test partition, including its last free
// allocatable block. Keep a written prefix across failing allocations and
// verify that the last close returns every data, index and inode resource.
static void pressure(const char* path) {
    struct statvfs before, volume;
    struct stat file;
    CHECK(!statvfs("/mnt/volume", &before));
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && !fstatvfs(fd, &volume));
    CHECK(volume.f_fsid == before.f_fsid && volume.f_frsize == 4096);
    CHECK(volume.f_blocks && volume.f_blocks <= (300U << 20) / volume.f_frsize);
    CHECK(volume.f_bavail && volume.f_bavail < volume.f_bfree);
    char data[4096];
    memset(data, 0x6a, sizeof(data));
    CHECK(write(fd, data, sizeof(data)) == sizeof(data));
    CHECK(!fsync(fd));
    // A multi-edit request can retain a committed prefix on failure.
    CHECK(posix_fallocate(fd, 0, volume.f_blocks * volume.f_frsize) == ENOSPC);
    CHECK(!fstat(fd, &file));
    CHECK(file.st_size >= (off_t)sizeof(data));
    for (;;) {
        CHECK(!fstatvfs(fd, &volume));
        if (!volume.f_bavail)
            break;
        off_t amount = volume.f_bavail;
        for (;;) {
            CHECK(!fstat(fd, &file));
            int error = posix_fallocate(fd, file.st_size, amount * volume.f_frsize);
            if (!error)
                break;
            CHECK(error == ENOSPC && amount > 1);
            amount /= 2;
        }
    }
    CHECK(!fstat(fd, &file));
    CHECK(pwrite(fd, "x", 1, file.st_size) < 0 && errno == ENOSPC);
    CHECK(pwrite(fd, "y", 1, 0) == 1);
    CHECK(!fsync(fd));
    memset(data, 0, sizeof(data));
    CHECK(pread(fd, data, sizeof(data), 0) == sizeof(data) && data[0] == 'y');
    for (size_t i = 1; i < sizeof(data); ++i)
        CHECK(data[i] == 0x6a);
    CHECK(!unlink(path));
    CHECK(!fstat(fd, &file) && !file.st_nlink);
    CHECK(!close(fd) && !statvfs("/mnt/volume", &volume));
    CHECK(volume.f_bavail == before.f_bavail && volume.f_bfree == before.f_bfree);
    CHECK(volume.f_ffree == before.f_ffree);
    puts("extent-stress: ENOSPC, reserved blocks, overwrite and final-close reuse verified");
}

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "periodic"))
        periodic(argv[2]);
    else if (argc == 3 && !strcmp(argv[1], "pressure"))
        pressure(argv[2]);
    else if (argc == 4) {
        state = seed = strtoul(argv[2], NULL, 0);
        unsigned steps = strtoul(argv[3], NULL, 0);
        CHECK(seed && steps);
        mixed(argv[1], steps);
    } else {
        fputs("usage: extent-stress TARGET SEED STEPS | periodic TARGET | pressure TARGET\n",
              stderr);
        return 2;
    }
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "userfs line %d: %s errno=%d\n", __LINE__, #x, errno);                 \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static void* append(void* context) {
    int fd = open("append", O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    for (unsigned i = 0; i < 128; ++i) {
        unsigned record = (uintptr_t)context * 128 + i;
        CHECK(write(fd, &record, sizeof(record)) == sizeof(record));
    }
    CHECK(!close(fd));
    return NULL;
}

static void local_lock(int fd) {
    struct flock region = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    CHECK(!fcntl(fd, F_SETLK, &region));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        // A separate OPEN of the same inode observes the parent's lock.
        int other = open("a/test", O_RDWR);
        CHECK(other >= 0 && !fcntl(other, F_GETLK, &region));
        CHECK(region.l_type == F_WRLCK && region.l_pid == getppid());
        CHECK(!close(other));
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    region.l_type = F_UNLCK;
    CHECK(!fcntl(fd, F_SETLK, &region));
}

static void append_test(void) {
    int fd = open("append", O_CREAT | O_EXCL | O_RDONLY, 0600);
    CHECK(fd >= 0);
    pthread_t workers[4];
    for (uintptr_t i = 0; i < 4; ++i)
        CHECK(!pthread_create(&workers[i], NULL, append, (void*)i));
    for (unsigned i = 0; i < 4; ++i)
        CHECK(!pthread_join(workers[i], NULL));
    unsigned records[512], seen[512] = {0};
    CHECK(lseek(fd, 0, SEEK_END) == sizeof(records));
    CHECK(pread(fd, records, sizeof(records), 0) == sizeof(records));
    for (unsigned i = 0; i < 512; ++i)
        CHECK(records[i] < 512 && !seen[records[i]]++);
    CHECK(!close(fd) && !unlink("append"));
}

static void refused(const char* name, int code) {
    int a = open(".", O_RDONLY | O_DIRECTORY);
    int b = open(".", O_RDONLY | O_DIRECTORY);
    CHECK(a >= 0 && b >= 0);
    int fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && write(fd, "data", 4) == 4);
    CHECK(fsync(fd) == -1 && errno == code);
    CHECK(close(fd) == -1 && errno == code);
    CHECK(!unlink(name));
    CHECK(syncfs(a) == -1 && errno == code);
    CHECK(!syncfs(a));
    CHECK(syncfs(b) == -1 && errno == code);
    CHECK(!close(a) && !close(b));
}

static void flush_test(int dir) {
    int target = open("flush-check", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(target >= 0);
    int alias = dup(target);
    CHECK(alias >= 0);
    // dup2 must finish the displaced descriptor's FLUSH but cannot undo
    // replacement to report an error. The alias rules out a final RELEASE.
    CHECK(dup2(dir, target) == target);
    int probe = openat(target, "flush-check", O_RDONLY);
    char c;
    CHECK(probe >= 0 && read(probe, &c, 1) == 1 && c == 'F');
    CHECK(!close(probe) && !close(target));
    CHECK(close(alias) == -1 && errno == ENOSPC);
    CHECK(!unlink("flush-check"));
}

static void redirty_test(int dir) {
    // No sleeps or timer ordering assumptions. Wait until the asynchronous
    // flusher has write-protected our PTE and sent its first snapshot.
    alarm(15);
    CHECK(!mkfifoat(dir, "captured", 0600) && !mkfifoat(dir, "resume", 0600));
    int fd = open("redirty", O_CREAT | O_RDWR | O_EXCL, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, 4096));
    const struct timespec past[2] = {{1000, 0}, {1000, 0}};
    CHECK(!futimens(fd, past));
    char* map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    map[0] = 'A';
    int ready = openat(dir, "captured", O_RDONLY);
    char observed;
    CHECK(ready >= 0 && read(ready, &observed, 1) == 1 && observed == 'A');
    CHECK(!close(ready));
    map[0] = 'B';
    struct stat st;
    CHECK(!fstat(fd, &st) && st.st_mtim.tv_sec > past[1].tv_sec);
    // A stalled WRITE must not hold the cache worker or another inode.
    int other = open("parallel", O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(other >= 0 && write(other, "live", 4) == 4 && !fsync(other) && !close(other));
    int resume = openat(dir, "resume", O_WRONLY);
    CHECK(resume >= 0 && write(resume, "Y", 1) == 1 && !close(resume));
    CHECK(!msync(map, 4096, MS_SYNC) && !munmap(map, 4096) && !close(fd));
    int probe = openat(dir, "redirty", O_RDONLY);
    CHECK(probe >= 0 && read(probe, &observed, 1) == 1 && observed == 'B');
    CHECK(!close(probe) && !unlink("redirty") && !unlink("parallel"));
    CHECK(!unlinkat(dir, "captured", 0) && !unlinkat(dir, "resume", 0));
    alarm(0);
    puts("Userfs in-flight shared write and concurrent fence passed");
}

static void shared_test(const char* backing) {
    const size_t n = 3 * 1024 * 1024 + 73;
    unsigned char *source = malloc(n), *copy = malloc(n);
    CHECK(source && copy);
    for (size_t j = 0; j < n; ++j)
        source[j] = (unsigned char)(j ^ (j >> 9));
    int fd = open("mapped", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && write(fd, source, n) == (ssize_t)n);
    int reader = open("mapped", O_RDONLY);
    CHECK(reader >= 0 && read(reader, copy, n) == (ssize_t)n);
    CHECK(!memcmp(source, copy, n));
    CHECK(!syncfs(fd));
    CHECK(!close(reader));
    unsigned char* map = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    CHECK(!memcmp(map, source, n));
    map[0] = source[0] = 97;
    map[n - 1] = source[n - 1] = 53;
    // A full-page replacement must update a resident shared PTE. Shrinking
    // and regrowing through the last page must also discard its old tail.
    memset(source + 4096, 0xab, 4096);
    CHECK(pwrite(fd, source + 4096, 4096, 4096) == 4096);
    CHECK(!memcmp(map + 4096, source + 4096, 4096));
    CHECK(!ftruncate(fd, n - 65));
    CHECK(!ftruncate(fd, n));
    memset(source + n - 65, 0, 65);
    CHECK(!memcmp(map + n - 73, source + n - 73, 73));
    CHECK(!fsync(fd));
    CHECK(!close(fd));
    // Only the VMA now owns the opened file. This exceeds the pressure
    // profile's dirty credits several times before the explicit fence.
    for (size_t i = 0; i < n; i += 4096)
        map[i] = source[i] = (unsigned char)(source[i] ^ 0xa5);
    CHECK(!msync(map, n, MS_SYNC));
    CHECK(!munmap(map, n));
    int dir = open(backing, O_DIRECTORY | O_RDONLY);
    CHECK(dir >= 0);
    int probe = openat(dir, "mapped", O_RDONLY);
    CHECK(probe >= 0);
    struct stat st;
    CHECK(!fstat(probe, &st));
    if (st.st_size != (off_t)n)
        fprintf(stderr, "backing file size=%lld expected=%zu\n", (long long)st.st_size, n);
    CHECK(st.st_size == (off_t)n);
    for (size_t got = 0; got < n;) {
        ssize_t chunk = read(probe, copy + got, n - got);
        CHECK(chunk > 0);
        got += (size_t)chunk;
    }
    CHECK(!memcmp(copy, source, n));
    CHECK(!close(probe));
    flush_test(dir);
    redirty_test(dir);
    CHECK(!close(dir));
    CHECK(!unlink("mapped"));
    free(copy);
    free(source);
    int sync = open("sync", O_DSYNC | O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(sync >= 0 && pwrite(sync, "sync", 4, 8321) == 4);
    CHECK(!close(sync) && !unlink("sync"));
    refused("refuse", ENOSPC);
    refused("short", EIO);
    puts("Userfs shared mapping writeback passed");
}

int main(int argc, char** argv) {
    CHECK((argc == 2 || argc == 3) && chdir(argv[1]) == 0);
    int watch = inotify_init1(IN_NONBLOCK);
    CHECK(watch >= 0 && inotify_add_watch(watch, ".", IN_CREATE | IN_MOVED_TO | IN_DELETE) >= 0);
    CHECK(mkdir("a", 0700) == 0);
    CHECK(mkdir("a", 0700) == -1 && errno == EEXIST);
    CHECK(mkdir("b", 0700) == 0);
    struct stat st;
    CHECK(stat("a/test", &st) == -1 && errno == ENOENT);
    int fd = open("a/test", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    local_lock(fd);
    CHECK(write(fd, "abcdef", 6) == 6);
    char buf[1024];
    CHECK(pread(fd, buf, 6, 0) == 6 && !memcmp(buf, "abcdef", 6));
    CHECK(pwrite(fd, "A", 1, 2) == 1);
    CHECK(pread(fd, buf, 6, 0) == 6 && !memcmp(buf, "abAdef", 6));
    CHECK(fsync(fd) == 0);
    CHECK(fstat(fd, &st) == 0 && st.st_size == 6);
    CHECK(ftruncate(fd, 4) == 0);
    CHECK(chmod("a/test", 0640) == 0);
    CHECK(stat("a/test", &st) == 0 && (st.st_mode & 0777) == 0640 && st.st_size == 4);
    const struct timespec stamp[] = {{1700000000, 0}, {1700000200, 0}};
    CHECK(!futimens(fd, stamp) && !fstat(fd, &st));
    CHECK(st.st_mtim.tv_sec == stamp[1].tv_sec);
    CHECK(setxattr("a/test", "user.tag", "a\0b", 3, XATTR_CREATE) == 0);
    CHECK(getxattr("a/test", "user.tag", NULL, 0) == 3);
    CHECK(getxattr("a/test", "user.tag", buf, 3) == 3 && !memcmp(buf, "a\0b", 3));
    CHECK(listxattr("a/test", buf, sizeof(buf)) == 9 && !strcmp(buf, "user.tag"));
    CHECK(removexattr("a/test", "user.tag") == 0);
    CHECK(link("a/test", "b/link") == 0);
    CHECK(symlink("link", "b/sym") == 0);
    CHECK(readlink("b/sym", buf, sizeof(buf)) == 4 && !memcmp(buf, "link", 4));
    CHECK(stat("b/sym", &st) == 0 && st.st_size == 4 && st.st_nlink == 2);
    CHECK(rename("a/test", "b/moved") == 0);
    CHECK(unlink("b/link") == 0 && unlink("b/sym") == 0);
    CHECK(unlink("b/moved") == 0);
    CHECK(pread(fd, buf, 6, 0) == 4 && !memcmp(buf, "abAd", 4));
    CHECK(close(fd) == 0);
    CHECK(rename("b", "c") == 0);
    CHECK(rmdir("c") == 0 && rmdir("a") == 0);
    CHECK(read(watch, buf, sizeof(buf)) > 0);
    CHECK(close(watch) == 0);
    append_test();
    if (argc == 3)
        shared_test(argv[2]);
    puts("Userfs writable operations passed");
    return 0;
}

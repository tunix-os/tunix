// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/sysctl.h>
#include <tunix/process_info.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <glob.h>
#include <dirent.h>
#include <sys/uio.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <time.h>
#include <pthread.h>
#include <sys/acl.h>
#include <sys/xattr.h>
#include <sys/fs.h>
#include <sys/fiemap.h>
#include <sys/prctl.h>
#include <tunix/capability.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <signal.h>
#include <aio.h>
#include <unistd.h>

#if TUNIX_EXT2_WRITE_TEST || TUNIX_FAT32_WRITE_TEST
namespace {
void mapping_check(bool ok, unsigned line) {
    if (!ok) {
        printf("file-mmap: failed line=%u errno=%d\n", line, errno);
        _exit(91);
    }
}

#define MAP_CHECK(x) mapping_check(bool(x), __LINE__)

void lockf_test() {
    const char* path = "/mnt/work/lockf";
    const auto owner = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    int ready[2];
    MAP_CHECK(owner >= 0 && !pipe(ready) && lseek(owner, 16, SEEK_SET) == 16);
    MAP_CHECK(!lockf(owner, F_LOCK, -8) && !lockf(owner, F_TEST, -8));
    MAP_CHECK(lockf(owner, -1, 1) == -1 && errno == EINVAL);
    const auto child = fork();
    MAP_CHECK(child >= 0);
    if (!child) {
        close(ready[0]);
        const auto peer = open(path, O_RDWR);
        MAP_CHECK(peer >= 0 && lseek(peer, 16, SEEK_SET) == 16);
        // Locking from offset 16 onward leaves the parent's range disjoint.
        MAP_CHECK(!lockf(peer, F_TLOCK, 0) && !lockf(peer, F_ULOCK, 0));
        MAP_CHECK(lockf(peer, F_TEST, -8) == -1 && errno == EACCES);
        MAP_CHECK(lockf(peer, F_TLOCK, -8) == -1 && errno == EAGAIN);
        MAP_CHECK(write(ready[1], "r", 1) == 1);
        MAP_CHECK(!lockf(peer, F_LOCK, -8) && lseek(peer, 0, SEEK_CUR) == 16);
        MAP_CHECK(!lockf(peer, F_ULOCK, -8) && !close(peer));
        _exit(0);
    }
    close(ready[1]);
    char byte;
    MAP_CHECK(read(ready[0], &byte, 1) == 1 && byte == 'r' && !lockf(owner, F_ULOCK, -8));
    int status;
    MAP_CHECK(waitpid(child, &status, 0) == child && !status);
    MAP_CHECK(!close(ready[0]) && !close(owner) && !unlink(path));
    puts("userspace: lockf ranges and process ownership passed");
}

void flock_test() {
    const char* path = "/mnt/work/flock";
    const auto owner = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    const auto peer = open(path, O_RDONLY);
    const auto alias = dup(owner);
    MAP_CHECK(owner >= 0 && peer >= 0 && alias >= 0 && !flock(alias, LOCK_EX));
    MAP_CHECK(flock(peer, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    MAP_CHECK(!lockf(owner, F_TLOCK, 0) && !lockf(owner, F_ULOCK, 0));

    const auto child = fork();
    MAP_CHECK(child >= 0);
    if (!child) {
        MAP_CHECK(!flock(alias, LOCK_UN) && !flock(peer, LOCK_EX | LOCK_NB));
        _exit(0);
    }
    int status;
    MAP_CHECK(waitpid(child, &status, 0) == child && !status);
    // The child shared the peer description too, so its lock survived exit.
    MAP_CHECK(flock(owner, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    MAP_CHECK(!flock(peer, LOCK_SH) && !flock(owner, LOCK_SH));
    MAP_CHECK(flock(owner, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    MAP_CHECK(!flock(peer, LOCK_EX | LOCK_NB) && !flock(peer, LOCK_UN));
    MAP_CHECK(!flock(owner, LOCK_EX | LOCK_NB));

    int sockets[2];
    MAP_CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
    alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
    char byte = 'f';
    iovec vector{&byte, 1};
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_len = CMSG_LEN(sizeof(int));
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(header), &owner, sizeof(owner));
    MAP_CHECK(sendmsg(sockets[0], &message, 0) == 1 && !close(owner) && !close(alias));
    MAP_CHECK(flock(peer, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    MAP_CHECK(recvmsg(sockets[1], &message, 0) == 1);
    header = CMSG_FIRSTHDR(&message);
    MAP_CHECK(header && header->cmsg_type == SCM_RIGHTS &&
              header->cmsg_len == CMSG_LEN(sizeof(int)));
    int retained;
    memcpy(&retained, CMSG_DATA(header), sizeof(retained));
    MAP_CHECK(!close(retained) && !flock(peer, LOCK_EX | LOCK_NB));
    MAP_CHECK(!close(sockets[0]) && !close(sockets[1]));

    const auto confined = dup(peer);
    uint64_t rights;
    MAP_CHECK(confined >= 0 && !tunix_fd_rights_get(confined, &rights) &&
              !tunix_fd_rights_limit(confined, rights & ~TU_RIGHT_LOCK));
    MAP_CHECK(flock(confined, LOCK_UN) == -1 && errno == EPERM);
    MAP_CHECK(!close(confined));

    int entered[2];
    const auto waiter = open(path, O_RDONLY);
    MAP_CHECK(waiter >= 0 && !pipe(entered));

    struct Attempt {
        int fd, entered;
    } attempt{waiter, entered[1]};

    const auto acquire = +[](void* context) -> void* {
        const auto& attempt = *static_cast<Attempt*>(context);
        MAP_CHECK(write(attempt.entered, "w", 1) == 1);
        return reinterpret_cast<void*>(uintptr_t(flock(attempt.fd, LOCK_EX) ? errno : 0));
    };
    alarm(5);
    const timespec settle{0, 20000000};
    pthread_t worker;
    void* result;
    MAP_CHECK(!pthread_create(&worker, nullptr, acquire, &attempt) &&
              read(entered[0], &byte, 1) == 1);
    MAP_CHECK(!nanosleep(&settle, nullptr) && !pthread_cancel(worker) &&
              !pthread_join(worker, &result) && result == PTHREAD_CANCELED);
    MAP_CHECK(!pthread_create(&worker, nullptr, acquire, &attempt) &&
              read(entered[0], &byte, 1) == 1);
    MAP_CHECK(!nanosleep(&settle, nullptr) && !close(waiter) && !pthread_join(worker, &result) &&
              uintptr_t(result) == EBADF);
    alarm(0);
    MAP_CHECK(!close(entered[0]) && !close(entered[1]) && !close(peer) && !unlink(path));

    const auto dir = open("/mnt/work", O_RDONLY | O_DIRECTORY);
    const auto other_dir = open("/mnt/work", O_RDONLY | O_DIRECTORY);
    MAP_CHECK(dir >= 0 && other_dir >= 0 && !flock(dir, LOCK_EX | LOCK_NB));
    MAP_CHECK(flock(other_dir, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    MAP_CHECK(!close(dir) && !flock(other_dir, LOCK_EX | LOCK_NB) && !close(other_dir));
    puts("userspace: flock descriptions, conversions and transferred ownership passed");
}

void file_size_limit_test(bool allocate) {
    const char* path = "/mnt/work/fsize";
    const auto fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    const auto append = open(path, O_WRONLY | O_APPEND);
    MAP_CHECK(fd >= 0 && append >= 0);
    rlimit original;
    MAP_CHECK(!getrlimit(RLIMIT_FSIZE, &original));
    const rlimit limited{8, original.rlim_max};
    sigset_t signals, previous;
    sigemptyset(&signals);
    sigaddset(&signals, SIGXFSZ);
    MAP_CHECK(!pthread_sigmask(SIG_BLOCK, &signals, &previous));
    MAP_CHECK(!setrlimit(RLIMIT_FSIZE, &limited));
    const timespec instant{};
    auto expect_signal = [&] {
        siginfo_t info{};
        MAP_CHECK(sigtimedwait(&signals, &info, &instant) == SIGXFSZ && info.si_code == SI_KERNEL);
    };

    MAP_CHECK(write(fd, "12345", 5) == 5);
    iovec vectors[]{{const_cast<char*>("ab"), 2}, {const_cast<char*>("cd"), 2}};
    MAP_CHECK(writev(append, vectors, 2) == 3);
    MAP_CHECK(sigtimedwait(&signals, nullptr, &instant) == -1 && errno == EAGAIN);
    MAP_CHECK(write(append, "", 0) == 0 && lseek(append, 0, SEEK_CUR) == 8);
    MAP_CHECK(pwrite(fd, "x", 1, 8) == -1 && errno == EFBIG);
    expect_signal();
    MAP_CHECK(ftruncate(fd, 9) == -1 && errno == EFBIG);
    expect_signal();
    if (allocate) {
        MAP_CHECK(posix_fallocate(fd, 7, 2) == EFBIG);
        expect_signal();
    }
    char byte = 'z';
    aiocb request{};
    request.aio_fildes = append;
    request.aio_buf = &byte;
    request.aio_nbytes = 1;
    request.aio_sigevent.sigev_notify = SIGEV_NONE;
    const aiocb* requests[]{&request};
    const timespec timeout{2, 0};
    MAP_CHECK(!aio_write(&request) && !aio_suspend(requests, 1, &timeout));
    MAP_CHECK(aio_error(&request) == EFBIG && aio_return(&request) == -1 && errno == EFBIG);
    expect_signal();

    char result[8];
    MAP_CHECK(pread(fd, result, sizeof(result), 0) == sizeof(result) &&
              !memcmp(result, "12345abc", 8));
    MAP_CHECK(!setrlimit(RLIMIT_FSIZE, &original) && !ftruncate(fd, 24));
    MAP_CHECK(!setrlimit(RLIMIT_FSIZE, &limited) && !ftruncate(fd, 16));
    MAP_CHECK(!setrlimit(RLIMIT_FSIZE, &original));
    MAP_CHECK(!pthread_sigmask(SIG_SETMASK, &previous, nullptr));
    MAP_CHECK(!close(append) && !close(fd) && !unlink(path));
    puts("userspace: file size limits, short append and asynchronous rejection passed");
}

uint64_t resident_file_test_bytes() {
    struct tunix_process_query_v2 query{};
    query.version = TU_PROCESS_INFO_VERSION_2;
    query.bytes = sizeof(query);
    query.pid = getpid();
    MAP_CHECK(!tunix_process_query_v2(&query) && query.count == 1 &&
              (query.records[0].base.valid & TU_PROCESS_RSS_VALID));
    return query.records[0].resident_bytes;
}

uint64_t cache_setting(const char* name, bool write = false, uint64_t value = 0) {
    tunix_sysctl_request request{};
    request.version = TUNIX_SYSCTL_VERSION;
    request.bytes = sizeof(request);
    request.operation = write ? TU_SYSCTL_WRITE : TU_SYSCTL_READ;
    strcpy(request.name, name);
    request.value = value;
    MAP_CHECK(!tunix_sysctl(&request));
    return request.value;
}

#if TUNIX_EXT2_WRITE_TEST
// A fault in the middle of a backend batch commits only complete records.
// Read the rest through a duplicate, then compare the entire stream against
// the single-record path after rewinding the original open description.
void directory_copy_test(int directory, size_t children) {
    const size_t bytes = (children + 2) * sizeof(tunix_dirent);
    auto* expected = static_cast<uint8_t*>(malloc(bytes));
    auto* pages = static_cast<uint8_t*>(
        mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    const int alias = dup(directory);
    MAP_CHECK(expected && pages != MAP_FAILED && alias >= 0);
    MAP_CHECK(!mprotect(pages + 4096, 4096, PROT_NONE));
    auto read = [](int fd, void* buffer, size_t size) {
        return tunix_syscall6(TU_GETDENTS, fd, uintptr_t(buffer), size, 0, 0, 0);
    };
    constexpr size_t prefix = 5 * sizeof(tunix_dirent);
    auto* start = pages + 4096 - prefix;
    MAP_CHECK(read(directory, start, prefix * 2) == long(prefix));
    memcpy(expected, start, prefix);
    MAP_CHECK(read(alias, pages + 4096, sizeof(tunix_dirent)) == -TU_EFAULT);
    MAP_CHECK(read(alias, expected + prefix, bytes - prefix) == long(bytes - prefix));
    tunix_dirent row;
    MAP_CHECK(!read(directory, &row, sizeof(row)) && !lseek(alias, 0, SEEK_SET));
    for (size_t offset = 0; offset < bytes; offset += sizeof(row)) {
        MAP_CHECK(read(directory, &row, sizeof(row)) == long(sizeof(row)));
        MAP_CHECK(!memcmp(&row, expected + offset, sizeof(row)));
    }
    MAP_CHECK(!read(alias, &row, sizeof(row)));
    MAP_CHECK(!munmap(pages, 8192) && !close(alias));
    free(expected);
    puts("userspace: directory batch partial copy, duplicate and rewind passed");
}

// Grow from a linear leaf through several HTree splits while candidate
// insertions and cached negatives compete for the same directory records.
// The current parent epoch must protect both create and rename, even if a
// former occupant remains live through a descriptor or another hard link.
void negative_lookup_tests(int directory) {
    constexpr unsigned count = 96;
    char name[224];
    auto select = [&](unsigned n) {
        memset(name, 'a' + n % 26, 192);
        snprintf(name + 192, sizeof(name) - 192, "-item-%u", n);
    };
    struct stat miss{};
    auto absent = [&](const char* path) {
        MAP_CHECK(fstatat(directory, path, &miss, 0) == -1 && errno == ENOENT);
    };
    for (unsigned i = 0; i < count; ++i) {
        select(i);
        absent(name);
        absent("incoming");
        const auto fd = openat(directory, "incoming", O_RDWR | O_CREAT | O_EXCL, 0600);
        MAP_CHECK(fd >= 0 && write(fd, &i, sizeof(i)) == sizeof(i));
        MAP_CHECK(!renameat(directory, "incoming", directory, name));
        MAP_CHECK(openat(directory, name, O_CREAT | O_EXCL | O_WRONLY, 0644) == -1 &&
                  errno == EEXIST);
        absent("incoming");
        MAP_CHECK(!close(fd));
    }
    directory_copy_test(directory, count);
    for (unsigned n = 0; n < count; ++n) {
        const unsigned i = (n * 37) % count;
        select(i);
        const auto fd = openat(directory, name, O_RDONLY);
        MAP_CHECK(fd >= 0 && !unlinkat(directory, name, 0));
        absent(name);
        unsigned value = count;
        MAP_CHECK(read(fd, &value, sizeof(value)) == sizeof(value) && value == i && !close(fd));
    }
    const auto live = openat(directory, "live", O_CREAT | O_EXCL | O_RDONLY, 0600);
    struct stat old{}, current{};
    MAP_CHECK(live >= 0 && !unlinkat(directory, "live", 0));
    const auto next = openat(directory, "live", O_CREAT | O_EXCL | O_RDWR, 0600);
    MAP_CHECK(next >= 0 && !fstat(live, &old) && !fstat(next, &current));
    MAP_CHECK(!old.st_nlink && current.st_nlink == 1 && old.st_ino != current.st_ino);
    MAP_CHECK(!close(live) && !close(next) && !unlinkat(directory, "live", 0));
    puts("userspace: directory miss, split, rename and survivor checks passed");
}
#endif

void metadata_cache_tests() {
    const auto inodes = cache_setting("vm.inode_cache_entries");
    const auto names = cache_setting("vm.dentry_cache_entries");
    const auto before = cache_setting("vm.metadata_reclaimed");
    cache_setting("vm.inode_cache_entries", true, 32);
    cache_setting("vm.dentry_cache_entries", true, 64);
    MAP_CHECK(!mkdir("/mnt/cachetest", 0700));
    // Warm a negative lookup, then change the directory through a retained FD.
    // Each mutation must invalidate the cached spelling immediately.
    int directory = open("/mnt/cachetest", O_RDONLY | O_DIRECTORY);
    struct stat observed{};
    MAP_CHECK(directory >= 0);
    for (unsigned i = 0; i < 2; ++i) {
        MAP_CHECK(stat("/mnt/cachetest/new", &observed) == -1 && errno == ENOENT);
        MAP_CHECK(stat("/mnt/cachetest/new", &observed) == -1 && errno == ENOENT);
        const int created = openat(directory, "new", O_CREAT | O_EXCL | O_RDWR, 0600);
        MAP_CHECK(created >= 0 && !close(created));
        MAP_CHECK(!stat("/mnt/cachetest/new", &observed));
        MAP_CHECK(!unlinkat(directory, "new", 0));
    }
#if TUNIX_EXT2_WRITE_TEST
    negative_lookup_tests(directory);
#endif
    MAP_CHECK(!close(directory));
    int held = open("/mnt/cachetest/held", O_CREAT | O_RDWR, 0600);
    int stable = open("/mnt/cachetest/stable", O_CREAT | O_RDWR, 0600);
    struct stat original{}, retained{}, after{};
    MAP_CHECK(held >= 0 && stable >= 0 && !fstat(stable, &original) && !fstat(held, &retained));
    MAP_CHECK(!close(stable));
    MAP_CHECK(!rename("/mnt/cachetest/stable", "/mnt/cachetest/renamed"));
    char path[64];
    for (unsigned i = 0; i < 128; ++i) {
        snprintf(path, sizeof(path), "/mnt/cachetest/file%u", i);
        int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
        MAP_CHECK(fd >= 0 && !close(fd));
    }
    MAP_CHECK(cache_setting("vm.metadata_reclaimed") > before);
    MAP_CHECK(!stat("/mnt/cachetest/renamed", &after) && after.st_ino == original.st_ino);
    MAP_CHECK(!fstat(held, &after) && after.st_ino == retained.st_ino);
    for (unsigned i = 0; i < 128; ++i) {
        snprintf(path, sizeof(path), "/mnt/cachetest/file%u", i);
        MAP_CHECK(!unlink(path));
    }
    MAP_CHECK(!unlink("/mnt/cachetest/held") && !close(held));
    MAP_CHECK(!unlink("/mnt/cachetest/renamed") && !rmdir("/mnt/cachetest"));
    cache_setting("vm.inode_cache_entries", true, inodes);
    cache_setting("vm.dentry_cache_entries", true, names);
    puts("userspace: metadata cache reclaim, retained paths and stable inode identity passed");
}

void mapping_bus(int signal, siginfo_t* info, void*) {
    _exit(signal == SIGBUS && info->si_code == BUS_ADRERR ? 0 : 92);
}

void file_write_prefix_tests() {
    constexpr size_t half = 65536;
    int fd = open("/mnt/write-prefix", O_CREAT | O_EXCL | O_RDWR, 0600);
    auto* input = static_cast<unsigned char*>(
        mmap(nullptr, 2 * half, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    auto* output = static_cast<unsigned char*>(malloc(half));
    MAP_CHECK(fd >= 0 && input != MAP_FAILED && output);
    memset(input, 0x35, 2 * half);
    MAP_CHECK(write(fd, input, 2 * half) == 2 * half);
    memset(input, 0x5a, half);
    MAP_CHECK(!mprotect(input + half, half, PROT_NONE));
    MAP_CHECK(pwrite(fd, input, 2 * half, 0) == half);
    MAP_CHECK(pread(fd, output, half, 0) == half);
    for (size_t i = 0; i < half; ++i)
        MAP_CHECK(output[i] == 0x5a);
    MAP_CHECK(pread(fd, output, half, half) == half);
    for (size_t i = 0; i < half; ++i)
        MAP_CHECK(output[i] == 0x35);
    MAP_CHECK(pwrite(fd, input + half, 4096, 0) == -1 && errno == EFAULT);
    MAP_CHECK(pwrite(fd, input + half, 4096, 3 * half) == -1 && errno == EFAULT);
    struct stat status;
    MAP_CHECK(!fstat(fd, &status) && status.st_size == 2 * half);
    // A path ending at the last mapped byte must not probe the guard page.
    constexpr char path[] = "/mnt/write-prefix";
    auto* edge = reinterpret_cast<char*>(input + half - sizeof(path));
    memcpy(edge, path, sizeof(path));
    MAP_CHECK(!stat(edge, &status) && status.st_size == 2 * half);
    input[half - 1] = 'x';
    MAP_CHECK(stat(edge, &status) == -1 && errno == EFAULT);
    MAP_CHECK(pread(fd, output, 4096, 0) == 4096);
    for (unsigned i = 0; i < 4096; ++i)
        MAP_CHECK(output[i] == 0x5a);
    MAP_CHECK(!fsync(fd) && !close(fd) && !unlink("/mnt/write-prefix"));
    MAP_CHECK(!munmap(input, 2 * half));
    free(output);
    puts("userspace: full overwrite, failed-copy preservation and short-write prefix passed");
}

// Separate topologies must agree on a single cache owner even when one
// process is tearing down the last PTE while the other refaults that PFN.
// Alternating private COW with shared reads catches a loan mistaken for an
// exclusive anonymous frame. Leave the file unlinked throughout the race.
void file_loan_race() {
    constexpr size_t pages = 65, page = 4096;
    constexpr auto path = "/mnt/loan-race";
    const auto fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    MAP_CHECK(fd >= 0 && !unlink(path));
    unsigned char buffer[page];
    for (unsigned i = 0; i < pages; ++i) {
        memset(buffer, i + 1, page);
        MAP_CHECK(write(fd, buffer, page) == ssize_t(page));
    }
    MAP_CHECK(!fsync(fd));
    int gate[2];
    MAP_CHECK(!pipe(gate));
    const auto child = fork();
    MAP_CHECK(child >= 0);
    char start = 's';
    if (child)
        MAP_CHECK(write(gate[1], &start, 1) == 1);
    else
        MAP_CHECK(read(gate[0], &start, 1) == 1);
    MAP_CHECK(!close(gate[0]) && !close(gate[1]));
    for (unsigned pass = 0; pass < 48; ++pass) {
        const bool cow = (pass & 1) == unsigned(child == 0);
        auto* map = static_cast<volatile unsigned char*>(
            mmap(nullptr, page * pages, cow ? PROT_READ | PROT_WRITE : PROT_READ,
                 cow ? MAP_PRIVATE : MAP_SHARED, fd, 0));
        MAP_CHECK(map != MAP_FAILED);
        for (unsigned n = 0; n < pages; ++n) {
            const auto i = child ? n : pages - n - 1;
            MAP_CHECK(map[i * page] == i + 1 && map[(i + 1) * page - 1] == i + 1);
            if (cow && (i + pass) % 4 == 0)
                map[i * page] = 0xff;
        }
        MAP_CHECK(!munmap((void*)map, pages * page));
    }
    if (!child)
        _exit(0);
    int status;
    MAP_CHECK(waitpid(child, &status, 0) == child && !status);
    for (unsigned i = 0; i < pages; ++i)
        MAP_CHECK(pread(fd, buffer, 1, i * page) == 1 && buffer[0] == i + 1);
    MAP_CHECK(!close(fd));
    puts("userspace: cross-process file loans, final unmap, refault and private COW passed");
}

void file_mapping_tests() {
    file_loan_race();
    file_write_prefix_tests();
    int fd = open("/mnt/mapped", O_CREAT | O_EXCL | O_RDWR, 0600);
    MAP_CHECK(fd >= 0 && !ftruncate(fd, 12288));
    auto* a = static_cast<volatile unsigned char*>(
        mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    auto* b = static_cast<volatile unsigned char*>(
        mmap(nullptr, 12288, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    auto* c = static_cast<volatile unsigned char*>(
        mmap(nullptr, 12288, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
    MAP_CHECK(a != MAP_FAILED && b != MAP_FAILED && c != MAP_FAILED && !a[0] && !a[8192]);
    a[0] = 17;
    a[4096] = 33;
    MAP_CHECK(b[0] == 17 && c[0] == 17);
    c[0] = 55;
    MAP_CHECK(a[0] == 17);
    unsigned char replacement[4096];
    memset(replacement, 17, sizeof(replacement));
    MAP_CHECK(pwrite(fd, replacement, sizeof(replacement), 0) == sizeof(replacement));
    MAP_CHECK(a[0] == 17 && b[14] == 17 && c[0] == 55 && !c[14]);
    unsigned char byte;
    MAP_CHECK(pread(fd, &byte, 1, 0) == 1 && byte == 17);
    byte = 42;
    MAP_CHECK(pwrite(fd, &byte, 1, 4096) == 1 && a[4096] == 42 && c[4096] == 42);
    MAP_CHECK(!msync((void*)a, 12288, MS_SYNC));
    a[0] = 18; // Writeback must re-admit this write, rather than lose its dirty state.
    MAP_CHECK(!fsync(fd) && pread(fd, &byte, 1, 0) == 1 && byte == 18);
    // Checked copyout into an unresolved mapping faults outside filesystem locks.
    MAP_CHECK(pread(fd, (void*)(b + 8192), 1, 0) == 1 && a[8192] == 18);
    MAP_CHECK(pwrite(fd, (const void*)(a + 8192), 1, 1) == 1 && a[1] == 18);
    auto child = fork();
    MAP_CHECK(child >= 0);
    if (!child) {
        a[2] = 77;
        c[0] = 66;
        _exit(c[0] == 66 ? 0 : 93);
    }
    int status;
    MAP_CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    MAP_CHECK(a[2] == 77 && c[0] == 55);
    child = fork();
    MAP_CHECK(child >= 0);
    if (!child) {
        struct sigaction action{};
        action.sa_sigaction = mapping_bus;
        action.sa_flags = SA_SIGINFO;
        MAP_CHECK(!sigaction(SIGBUS, &action, nullptr));
        byte = a[12288];
        (void)byte;
        _exit(94);
    }
    MAP_CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    c[4097] = 99;
    c[8192] = 111; // A whole beyond-EOF private page must retire without decoding.
    for (unsigned sweep = 0; sweep < 32; ++sweep)
        cache_setting("vm.compress.reclaim_pages", true, 4096);
    MAP_CHECK(!ftruncate(fd, 4097));
    MAP_CHECK(c[0] == 55 && c[4096] == 42 && c[4097] == 0);
    child = fork();
    MAP_CHECK(child >= 0);
    if (!child) {
        struct sigaction action{};
        action.sa_sigaction = mapping_bus;
        action.sa_flags = SA_SIGINFO;
        MAP_CHECK(!sigaction(SIGBUS, &action, nullptr));
        byte = c[8192];
        (void)byte;
        _exit(95);
    }
    MAP_CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    MAP_CHECK(!ftruncate(fd, 12288) && !a[8192] && !b[8192]);
    MAP_CHECK(!mprotect((void*)(a + 4096), 4096, PROT_READ));
    MAP_CHECK(!mprotect((void*)(a + 4096), 4096, PROT_READ | PROT_WRITE));
    a[4096] = 70;
    MAP_CHECK(b[4096] == 70);
    int ro = open("/mnt/mapped", O_RDONLY);
    MAP_CHECK(ro >= 0);
    auto* r = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, ro, 0);
    MAP_CHECK(r != MAP_FAILED && mprotect(r, 4096, PROT_READ | PROT_WRITE) == -1 &&
              errno == EACCES);
    MAP_CHECK(mprotect(r, 4096, PROT_READ | PROT_EXEC) == -1 && errno == EACCES);
    MAP_CHECK(!munmap(r, 4096) && !close(ro));
    MAP_CHECK(!unlink("/mnt/mapped") && !close(fd));
    a[3] = 88;
    MAP_CHECK(b[3] == 88 && !msync((void*)a, 4096, MS_ASYNC));
    MAP_CHECK(!munmap((void*)(a + 4096), 4096) && !munmap((void*)a, 4096));
    MAP_CHECK(!munmap((void*)(a + 8192), 8192) && !munmap((void*)b, 12288) &&
              !munmap((void*)c, 12288));
    puts(
        "userspace: file mmap shared/private, fork, EOF, truncate, msync and retained lifetime passed");
}

struct MappingRace {
    volatile unsigned char* data;
    bool stop = false;
};

void* mapping_writer(void* pointer) {
    auto& race = *static_cast<MappingRace*>(pointer);
    while (!__atomic_load_n(&race.stop, __ATOMIC_ACQUIRE)) {
        race.data[0] = 101;
        sched_yield();
    }
    return nullptr;
}

void file_mapping_pressure_tests() {
    const auto previous_budget = cache_setting("vm.file_cache_pages");
    cache_setting("vm.file_cache_pages", true, 32);
    constexpr size_t pages = 1100;
    int fd = open("/mnt/mapped-pressure", O_CREAT | O_EXCL | O_RDWR, 0600);
    MAP_CHECK(fd >= 0 && !ftruncate(fd, pages * 4096));
    auto* a = static_cast<volatile unsigned char*>(
        mmap(nullptr, pages * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    MAP_CHECK(a != MAP_FAILED);
    a[0] = 101;
    for (size_t i = 1; i < pages; ++i)
        MAP_CHECK(a[i * 4096] == 0);
    MAP_CHECK(a[0] == 101); // The oldest mapping must refault after bounded residency pressure.
    MappingRace race{a};
    pthread_t writer;
    MAP_CHECK(!pthread_create(&writer, nullptr, mapping_writer, &race));
    for (unsigned i = 0; i < 12; ++i) {
        MAP_CHECK(!fsync(fd));
        MAP_CHECK(!ftruncate(fd, 4096) && !ftruncate(fd, 12288));
        const auto child = fork();
        MAP_CHECK(child >= 0);
        if (!child)
            _exit(a[0] == 101 ? 0 : 96);
        int status;
        MAP_CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    }
    __atomic_store_n(&race.stop, true, __ATOMIC_RELEASE);
    MAP_CHECK(!pthread_join(writer, nullptr));
    unsigned char byte;
    MAP_CHECK(!fsync(fd) && pread(fd, &byte, 1, 0) == 1 && byte == 101);
    MAP_CHECK(!munmap((void*)a, pages * 4096) && !close(fd) && !unlink("/mnt/mapped-pressure"));
    cache_setting("vm.file_cache_pages", true, previous_budget);
    puts("userspace: file mmap bounded reclaim and concurrent writeback/truncate/fork passed");
}

#undef MAP_CHECK

struct NamespaceRace {
    bool done = false, writer_failed = false, reader_failed = false;
    unsigned reads = 0;
};

void* namespace_reader(void* pointer) {
    auto& test = *static_cast<NamespaceRace*>(pointer);
    do {
        const char* names[]{"/mnt/race-a", "/mnt/race-b"};
        for (const char* name : names) {
            int fd = open(name, O_RDONLY);
            if (fd < 0) {
                if (errno != ENOENT)
                    test.reader_failed = true;
                continue;
            }
            char byte;
            if (read(fd, &byte, 1) != 1 || byte != 'R' || close(fd))
                test.reader_failed = true;
            ++test.reads;
        }
    } while (!__atomic_load_n(&test.done, __ATOMIC_ACQUIRE));
    return nullptr;
}

void* namespace_writer(void* pointer) {
    auto& test = *static_cast<NamespaceRace*>(pointer);
    for (unsigned i = 0; i < 24; ++i) {
        if (rename("/mnt/race-a", "/mnt/race-b") || rename("/mnt/race-b", "/mnt/race-a"))
            test.writer_failed = true;
        const int fd = open("/mnt/race-transient", O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0 || unlink("/mnt/race-transient") || write(fd, "U", 1) != 1 || close(fd))
            test.writer_failed = true;
    }
    __atomic_store_n(&test.done, true, __ATOMIC_RELEASE);
    return nullptr;
}

bool namespace_race() {
    int fd = open("/mnt/race-a", O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd < 0 || write(fd, "R", 1) != 1 || close(fd))
        return false;
    NamespaceRace test;
    pthread_t reader, writer;
    if (pthread_create(&reader, nullptr, namespace_reader, &test))
        return false;
    if (pthread_create(&writer, nullptr, namespace_writer, &test)) {
        __atomic_store_n(&test.done, true, __ATOMIC_RELEASE);
        pthread_join(reader, nullptr);
        return false;
    }
    const bool joined = !pthread_join(writer, nullptr) && !pthread_join(reader, nullptr);
    return joined && !test.writer_failed && !test.reader_failed && test.reads &&
           !unlink("/mnt/race-a");
}
}
#endif

#if TUNIX_EXT2_WRITE_TEST
namespace {
void check(bool ok, unsigned line) {
    if (!ok) {
        printf("filesystem-test: failed line=%u errno=%d\n", line, errno);
        _exit(90);
    }
}

#define REQUIRE(x) check(bool(x), __LINE__)

void timezone_file_tests() {
    // Construct a version 2 file with a 64-bit historical transition and a
    // recurring footer, independent of the host's zoneinfo database.
    uint8_t bytes[256]{};
    memcpy(bytes, "TZif2", 5);
    constexpr unsigned second = 44;
    memcpy(bytes + second, "TZif2", 5);
    bytes[second + 35] = 3;  // Transition count.
    bytes[second + 39] = 3;  // Local time type count.
    bytes[second + 43] = 12; // Designation bytes.
    size_t at = 2 * 44;
    auto append = [&](uint64_t value, unsigned width) {
        for (unsigned i = width; i; --i)
            bytes[at++] = value >> (8 * (i - 1));
    };
    constexpr time_t baseline = -2717650800, spring = 1710054000, fall = 1730613600;
    constexpr time_t changes[]{baseline, spring, fall};
    for (const auto transition : changes)
        append(transition, 8);
    bytes[at++] = 1;
    bytes[at++] = 2;
    bytes[at++] = 1;
    constexpr int offsets[] = {-17762, -18000, -14400};
    for (unsigned i = 0; i < 3; ++i) {
        append(uint32_t(offsets[i]), 4);
        bytes[at++] = i == 2;
        bytes[at++] = 4 * i;
    }
    constexpr char tail[] = "LMT\0EST\0EDT\0\nEST5EDT,M3.2.0,M11.1.0\n";
    memcpy(bytes + at, tail, sizeof(tail) - 1);
    at += sizeof(tail) - 1;
    const char* path = "/mnt/work/tz-file";
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    REQUIRE(fd >= 0 && write(fd, bytes, at) == ssize_t(at) && !close(fd));
    REQUIRE(!setenv("TZ", ":/mnt/work/tz-file", 1));

    tm value{};
    const time_t historical = baseline - 3600;
    REQUIRE(localtime_r(&historical, &value) && value.tm_gmtoff == -17762 &&
            !strcmp(value.tm_zone, "LMT") && mktime(&value) == historical);
    REQUIRE(localtime_r(&baseline, &value) && value.tm_gmtoff == -18000 &&
            !strcmp(value.tm_zone, "EST"));
    REQUIRE(localtime_r(&spring, &value) && value.tm_isdst && value.tm_hour == 3 &&
            !strcmp(value.tm_zone, "EDT"));
    value.tm_hour = 2;
    value.tm_min = 30;
    value.tm_isdst = -1;
    REQUIRE(mktime(&value) == spring + 1800 && value.tm_hour == 3);
    const time_t repeated = fall - 1800;
    REQUIRE(localtime_r(&repeated, &value) && value.tm_isdst && mktime(&value) == repeated);
    value.tm_isdst = 0;
    REQUIRE(mktime(&value) == repeated + 3600 && value.tm_hour == 1 && !value.tm_isdst);
    const time_t future = 4118126400; // 2100-07-01, recurring US DST.
    REQUIRE(localtime_r(&future, &value) && value.tm_isdst && mktime(&value) == future);

    REQUIRE(!unlink(path) && localtime_r(&future, &value)); // Cache is an owned snapshot.
    const char* bad = "/mnt/work/tz-bad";
    fd = open(bad, O_CREAT | O_EXCL | O_WRONLY, 0600);
    bytes[2 * 44 + 3 * 8] = 3; // Invalid transition type.
    REQUIRE(fd >= 0 && write(fd, bytes, at) == ssize_t(at) && !close(fd));
    REQUIRE(!setenv("TZ", ":/mnt/work/tz-bad", 1));
    REQUIRE(!localtime_r(&baseline, &value) && errno == EINVAL && !unlink(bad));
    REQUIRE(!unsetenv("TZ"));
    puts("userspace: TZif history, future rules, wall-time conversion and validation passed");
}

void file_future_locks() {
    const char* path = "/mnt/work/future-lock";
    const int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    constexpr size_t page = 4096;
    REQUIRE(fd >= 0 && write(fd, "Q", 1) == 1 && !ftruncate(fd, page));
    rlimit original;
    REQUIRE(!getrlimit(RLIMIT_MEMLOCK, &original));
    const rlimit small{2 * page, original.rlim_max};
    REQUIRE(!setrlimit(RLIMIT_MEMLOCK, &small) && !mlockall(MCL_FUTURE));
    REQUIRE(mmap(nullptr, 2 * page, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED &&
            errno == EAGAIN);
    auto* first = static_cast<char*>(mmap(nullptr, page, PROT_READ, MAP_PRIVATE, fd, 0));
    auto* second = static_cast<char*>(mmap(nullptr, page, PROT_READ, MAP_SHARED, fd, 0));
    REQUIRE(first != MAP_FAILED && second != MAP_FAILED && *first == 'Q' && *second == 'Q');
    REQUIRE(mmap(nullptr, page, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EAGAIN);
    REQUIRE(!munmap(first, page) && !munmap(second, page) && !munlockall());
    REQUIRE(!setrlimit(RLIMIT_MEMLOCK, &original) && !close(fd) && !unlink(path));
    puts("userspace: ext2 future memory locking and EOF rollback passed");
}

// Keep the test body on a prefaulted text page so aggregate RSS can detect
// removal of a locked alias independently of demand-paged test instructions.
[[gnu::noinline, gnu::aligned(4096)]] void file_locked_relayout() {
    constexpr size_t page = 4096;
    constexpr size_t pages = 16;
    const char* path = "/mnt/work/locked-holes";
    const int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    REQUIRE(fd >= 0 && !ftruncate(fd, pages * page));
    auto* bytes =
        static_cast<char*>(mmap(nullptr, pages * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    REQUIRE(bytes != MAP_FAILED && !mlock(bytes, pages * page));
    (void)resident_file_test_bytes();
    const auto before = resident_file_test_bytes();
    for (size_t i = 0; i < pages; ++i) {
        const auto at = i * page + 17;
        REQUIRE(pwrite(fd, "A", 1, at) == 1 && !posix_fallocate(fd, at + 2048, 1));
    }
    // Sample before touching the aliases again. Refaulting the new bytes
    // would hide any translation withdrawal during sparse extent allocation.
    REQUIRE(resident_file_test_bytes() == before);
    for (size_t i = 0; i < pages; ++i)
        REQUIRE(bytes[i * page + 17] == 'A' && bytes[i * page + 2065] == 0);
    const auto boundary = (pages - 1) * page;
    struct stat full{}, shortened{};
    REQUIRE(!fstat(fd, &full) && !fstat(fd, &shortened));
    const auto before_shrink = resident_file_test_bytes();
    REQUIRE(!ftruncate(fd, boundary + 2048));
    REQUIRE(resident_file_test_bytes() == before_shrink);
    REQUIRE(!fstat(fd, &shortened));
    if (full.st_blksize <= 2048)
        REQUIRE(shortened.st_blocks < full.st_blocks);
    REQUIRE(bytes[boundary + 17] == 'A' && bytes[boundary + 2065] == 0);
    const auto before_growth = resident_file_test_bytes();
    REQUIRE(!ftruncate(fd, pages * page));
    REQUIRE(resident_file_test_bytes() == before_growth);
    REQUIRE(pwrite(fd, "B", 1, boundary + 2065) == 1 && bytes[boundary + 2065] == 'B');
    REQUIRE(!fsync(fd) && !munlock(bytes, pages * page) && !munmap(bytes, pages * page) &&
            !close(fd) && !unlink(path));
    puts("userspace: ext2 locked aliases survive write, allocation and truncate passed");
}

void resident_transfer_tests() {
    constexpr size_t page = 4096, bytes = 16 * page, span = bytes + page;
    const char* path = "/mnt/work/transfer";
    auto* src = static_cast<unsigned char*>(
        mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    auto* dst = static_cast<unsigned char*>(
        mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    const int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    REQUIRE(src != MAP_FAILED && dst != MAP_FAILED && fd >= 0);
    for (size_t i = 0; i < span; ++i)
        src[i] = static_cast<unsigned char>((i * 29) ^ (i >> 8));
    memset(dst, 0x42, span);
    REQUIRE(write(fd, dst, span) == span);
    // Both sides span 17 pages, but split at different byte boundaries.
    REQUIRE(pwrite(fd, src + 57, bytes, page - 1) == bytes);
    REQUIRE(pread(fd, dst + 101, bytes, page - 1) == bytes);
    REQUIRE(!memcmp(src + 57, dst + 101, bytes) && dst[100] == 0x42 && dst[bytes + 101] == 0x42);

    // Failure at the far edge of one syscall window must not publish its
    // prefix. Use less than 16 filesystem blocks even on a 1 KiB volume.
    REQUIRE(!mprotect(src + bytes, page, PROT_NONE));
    REQUIRE(pwrite(fd, src + bytes - page, page + 1, page) == -1 && errno == EFAULT);
    // A copy fault in the second page of an aligned append must not expose
    // the first page or change the file size. A later append can reuse it.
    REQUIRE(pwrite(fd, src + bytes - page, 2 * page, span) == -1 && errno == EFAULT);
    struct stat unchanged{};
    REQUIRE(!fstat(fd, &unchanged) && unchanged.st_size == span);
    REQUIRE(pwrite(fd, src + 9, 2 * page, span) == 2 * page);
    REQUIRE(pread(fd, dst, 2 * page, span) == 2 * page && !memcmp(src + 9, dst, 2 * page));
    REQUIRE(!mprotect(dst + bytes, page, PROT_READ));
    REQUIRE(pread(fd, dst + bytes, 1, 0) == -1 && errno == EFAULT);
    REQUIRE(pread(fd, dst, 2 * page, page) == 2 * page);
    REQUIRE(!memcmp(src + 58, dst, 2 * page));
    const auto first = dst[0];

    // A child's destination must fault privately. File-backed I/O can
    // fault back through this very inode and must leave the cache first.
    const auto child = fork();
    REQUIRE(child >= 0);
    if (!child)
        _exit(pread(fd, dst, page - 1, 0) == page - 1 && dst[0] == 0x42 ? 0 : 51);
    int status;
    REQUIRE(waitpid(child, &status, 0) == child && !status && dst[0] == first && first != 0x42);
    auto* mapped =
        static_cast<unsigned char*>(mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    REQUIRE(mapped != MAP_FAILED);
    REQUIRE(pread(fd, mapped, page - 1, page) == page - 1 && !memcmp(mapped, dst, page - 1));
    REQUIRE(pwrite(fd, mapped + page, page, 0) == page && !memcmp(mapped, dst, page));
    REQUIRE(pwrite(fd, mapped, page, span + 2 * page) == page);
    REQUIRE(pread(fd, dst, page, span + 2 * page) == page && !memcmp(mapped, dst, page));
    REQUIRE(!munmap(mapped, span) && !munmap(src, span) && !munmap(dst, span));
    REQUIRE(!fsync(fd) && !close(fd) && !unlink(path));
    puts("userspace: resident scalar transfers, failed copy, COW and file alias passed");
}

void mapped_window_tests() {
    // Use a nonzero file offset, repeated protection boundaries and both
    // aliases. Adjacent page admission must not override per-VMA permissions,
    // fault COW pages back into the file or leak writeback to a new layout.
    const auto reads = cache_setting("vm.fault_around_pages");
    const auto writes = cache_setting("vm.page_mkwrite_pages");
    const auto dirty = cache_setting("vm.dirty_device_pages");
    cache_setting("vm.dirty_device_pages", true, 128);
    constexpr size_t page = 4096, pages = 263, bytes = pages * page;
    const char* path = "/mnt/work/mapped-window";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    REQUIRE(fd >= 0);
    char block[page];
    memset(block, 3, page);
    for (unsigned i = 0; i <= pages; ++i)
        REQUIRE(write(fd, block, page) == ssize_t(page));
    REQUIRE(!fsync(fd));
    constexpr unsigned limits[]{1, 7, 64};
    for (auto limit : limits) {
        cache_setting("vm.page_mkwrite_pages", true, limit);
        cache_setting("vm.fault_around_pages", true, limit == 64 ? 512 : limit);
        auto* a = static_cast<volatile unsigned char*>(
            mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, page));
        auto* b = static_cast<volatile unsigned char*>(
            mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, page));
        REQUIRE(a != MAP_FAILED && b != MAP_FAILED);
        for (unsigned i = 0; i < pages; ++i) {
            REQUIRE(b[i * page] == a[i * page]);
            if (i % 5 == 2)
                b[i * page] = 0xab;
        }
        for (unsigned i = 0; i < pages; ++i)
            a[i * page] = (i + limit) % 127;
        REQUIRE(!msync((void*)a, bytes, MS_SYNC));
        for (unsigned i = 0; i < pages; ++i) {
            REQUIRE(a[i * page] == (i + limit) % 127);
            REQUIRE(b[i * page] == (i % 5 == 2 ? 0xab : (i + limit) % 127));
        }
        const auto child = fork();
        REQUIRE(child >= 0);
        if (!child) {
            struct sigaction action{};
            action.sa_handler = [](int signal) { _exit(signal == SIGSEGV ? 0 : 1); };
            REQUIRE(!sigaction(SIGSEGV, &action, nullptr));
            REQUIRE(!mprotect((void*)(a + 17 * page), page, PROT_READ));
            for (unsigned i = 0; i < 17; ++i)
                a[i * page + 2] = 0xb1;
            a[17 * page + 2] = 0xb1;
            _exit(91);
        }
        int status;
        REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        REQUIRE(a[16 * page + 2] == 0xb1 && a[17 * page + 2] == 3);
        REQUIRE(!ftruncate(fd, page * 12) && !ftruncate(fd, bytes + page));
        REQUIRE(a[18 * page] == 0 && a[pages * page - 1] == 0);
        REQUIRE(!munmap((void*)a, bytes) && !munmap((void*)b, bytes));
        for (unsigned i = 12; i <= pages; ++i)
            REQUIRE(pwrite(fd, block, page, i * page) == ssize_t(page));
        REQUIRE(!fsync(fd));
    }
    REQUIRE(!close(fd) && !unlink(path));
    cache_setting("vm.page_mkwrite_pages", true, writes);
    cache_setting("vm.fault_around_pages", true, reads);
    cache_setting("vm.dirty_device_pages", true, dirty);
    puts("userspace: file fault windows, COW, protections, dirty pressure and truncate passed");
}

void extent_range_tests() {
    const char* path = "/mnt/work/ranges";
    constexpr off_t page = 4096, bytes = 8 * page;
    constexpr auto keep = FALLOC_FL_KEEP_SIZE;
    constexpr auto punch = FALLOC_FL_PUNCH_HOLE | keep;
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    REQUIRE(fd >= 0);
    REQUIRE(fallocate(fd, FALLOC_FL_PUNCH_HOLE, 0, bytes) == -1 && errno == EINVAL);
    REQUIRE(fallocate(fd, punch | FALLOC_FL_ZERO_RANGE, 0, bytes) == -1 && errno == EINVAL);
    REQUIRE(fallocate(fd, 0x1000, 0, bytes) == -1 && errno == ENOTSUP);
    REQUIRE(!fallocate(fd, keep, 0, bytes));
    struct stat st{};
    REQUIRE(!fstat(fd, &st) && !st.st_size && st.st_blocks >= bytes / 512);
    REQUIRE(!ftruncate(fd, bytes) && lseek(fd, 0, SEEK_DATA) == -1 && errno == ENXIO);
    auto* data =
        static_cast<char*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    REQUIRE(data != MAP_FAILED);
    memset(data, 0x57, bytes);
    REQUIRE(!fstat(fd, &st));
    const auto sectors = st.st_blocks;
    REQUIRE(!fallocate(fd, punch, page + 19, 4 * page));
    REQUIRE(!fstat(fd, &st) && st.st_size == bytes && st.st_blocks < sectors);
    for (off_t i = 0; i < bytes; ++i)
        REQUIRE(data[i] == (i >= page + 19 && i < 5 * page + 19 ? 0 : 0x57));
    REQUIRE(lseek(fd, 2 * page, SEEK_HOLE) == 2 * page);
    REQUIRE(lseek(fd, 2 * page, SEEK_DATA) == 5 * page);
    data[3 * page] = 42;
    data[3 * page + 32] = 43;
    data[6 * page + 23] = 44;
    REQUIRE(!fallocate(fd, FALLOC_FL_ZERO_RANGE, 3 * page + 1, 3 * page + 19));
    REQUIRE(data[3 * page] == 42 && data[3 * page + 32] == 0 && data[6 * page + 23] == 44);
    REQUIRE(lseek(fd, 4 * page, SEEK_HOLE) == 4 * page);
    REQUIRE(!fallocate(fd, FALLOC_FL_ZERO_RANGE | keep, bytes + 9, page));
    REQUIRE(!fstat(fd, &st) && st.st_size == bytes);
    REQUIRE(!fallocate(fd, FALLOC_FL_ZERO_RANGE, bytes + 11, 2 * page));
    REQUIRE(!fstat(fd, &st) && st.st_size == bytes + 11 + 2 * page);
    REQUIRE(!fallocate(fd, punch, st.st_size, page));
    REQUIRE(!msync(data, bytes, MS_SYNC) && !munmap(data, bytes) && !fsync(fd));
    char sample[32];
    REQUIRE(pread(fd, sample, sizeof(sample), 6 * page) == long(sizeof(sample)));
    REQUIRE(!sample[19] && sample[20] == 0x57 && sample[23] == 44);

    // An end just past EOF releases the entire last block. Extending the
    // file afterwards must return zeros through a previously faulted page.
    REQUIRE(!ftruncate(fd, 0) && pwrite(fd, "ABC", 3, page - 1) == 3);
    data = static_cast<char*>(mmap(nullptr, page * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    REQUIRE(data != MAP_FAILED && data[page] == 'B');
    data[page + 1] = 'D';
    REQUIRE(!fallocate(fd, punch, page, 3));
    REQUIRE(!fstat(fd, &st) && st.st_size == page + 2 && st.st_blocks <= page / 512);
    REQUIRE(lseek(fd, page, SEEK_DATA) == -1 && errno == ENXIO);
    REQUIRE(!ftruncate(fd, page * 2) && data[page - 1] == 'A');
    for (off_t i = page; i < page * 2; ++i)
        REQUIRE(!data[i]);
    REQUIRE(!munmap(data, 2 * page));
    REQUIRE(!close(fd) && !unlink(path));
    puts("userspace: ext4 keep-size, mapped hole punch and zero-range passed");
}

// An inode may gain set-ID bits while an old file description and shared
// writable mapping still exist. Neither can bypass the next privilege drop.
void privilege_drop_tests() {
    const char* path = "/mnt/work/change-setid";
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0700);
    REQUIRE(fd >= 0 && !ftruncate(fd, 4096));
    struct stat st{};
    auto set_id = [&] {
        REQUIRE(!fchmod(fd, 06750));
        REQUIRE(!fstat(fd, &st) && (st.st_mode & 06000) == 06000);
    };
    auto cleared = [&] { REQUIRE(!fstat(fd, &st) && !(st.st_mode & 06000)); };
    set_id();
    REQUIRE(pwrite(fd, "A", 1, 0) == 1);
    cleared();
    auto* page =
        static_cast<volatile char*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    REQUIRE(page != MAP_FAILED && page[0] == 'A');
    page[1] = 'B';
    set_id();
    page[2] = 'C';
    cleared();
    set_id();
    REQUIRE(pwrite(fd, "D", 1, 3) == 1 && page[3] == 'D');
    cleared();
    REQUIRE(!munmap(const_cast<char*>(page), 4096));
    set_id();
    REQUIRE(!ftruncate(fd, 4));
    cleared();
    char data[4]{};
    REQUIRE(pread(fd, data, sizeof(data), 0) == sizeof(data) && !memcmp(data, "ABCD", 4));
    REQUIRE(!fsync(fd) && !close(fd) && !unlink(path));
    puts("userspace: set-ID removal on sparse, mapped, resident and truncate edits passed");
}

void extent_report_tests(bool extents) {
    const auto fd = open("/mnt/work/report", O_RDWR | O_CREAT | O_EXCL, 0600);
    struct stat st{};
    REQUIRE(fd >= 0 && !fstat(fd, &st));
    const auto block = uint64_t(st.st_blksize);
    constexpr unsigned runs = 37;
    // A sparse file spanning more than two kernel copy windows. The last
    // allocation extends beyond EOF on ext4, and is unwritten.
    for (unsigned i = 0; i < runs - unsigned(extents); ++i)
        REQUIRE(pwrite(fd, "x", 1, 2 * i * block) == 1);
    if (extents)
        REQUIRE(!fallocate(fd, FALLOC_FL_KEEP_SIZE, 2 * (runs - 1) * block, block));
    alignas(fiemap) unsigned char bytes[sizeof(fiemap) + runs * sizeof(fiemap_extent)]{};
    auto* report = reinterpret_cast<fiemap*>(bytes);
    REQUIRE(ioctl(fd, FS_IOC_FIEMAP, report) < 0 && errno == EINVAL);
    report->fm_length = FIEMAP_MAX_OFFSET;
    report->fm_flags = 0x80000000 | FIEMAP_FLAG_SYNC;
    REQUIRE(ioctl(fd, FS_IOC_FIEMAP, report) < 0 && errno == EBADR);
    REQUIRE(report->fm_flags == 0x80000000);
    report->fm_flags = FIEMAP_FLAG_SYNC;
    int limited = dup(fd);
    REQUIRE(limited >= 0 &&
            !tunix_fd_rights_limit(limited, TU_RIGHT_STAT | TU_RIGHT_READ | TU_RIGHT_IOCTL));
    REQUIRE(ioctl(limited, FS_IOC_FIEMAP, report) < 0 && errno == EPERM);
    REQUIRE(!ioctl(fd, FS_IOC_FIEMAP, report) && report->fm_mapped_extents == runs);
    report->fm_flags = 0;
    report->fm_extent_count = runs;
    REQUIRE(!ioctl(limited, FS_IOC_FIEMAP, report) && report->fm_mapped_extents == runs);
    for (unsigned i = 0; i < runs; ++i) {
        const auto& e = report->fm_extents[i];
        REQUIRE(e.fe_logical == 2 * i * block && e.fe_physical && e.fe_length == block);
        REQUIRE(bool(e.fe_flags & FIEMAP_EXTENT_LAST) == (i == runs - 1));
        REQUIRE(bool(e.fe_flags & FIEMAP_EXTENT_UNWRITTEN) == (extents && i == runs - 1));
        REQUIRE(bool(e.fe_flags & FIEMAP_EXTENT_MERGED) == !extents);
        REQUIRE(!e.fe_reserved[0] && !e.fe_reserved64[1]);
    }
    // A short array must resume at the first non-hole and never move f_pos.
    report->fm_extent_count = 1;
    report->fm_start = block + 3;
    REQUIRE(!ioctl(fd, FS_IOC_FIEMAP, report) && report->fm_mapped_extents == 1);
    REQUIRE(report->fm_extents[0].fe_logical == 2 * block && lseek(fd, 0, SEEK_CUR) == 0);
    report->fm_length = block - 3;
    REQUIRE(!ioctl(fd, FS_IOC_FIEMAP, report) && !report->fm_mapped_extents);
    report->fm_start = UINT64_MAX;
    REQUIRE(ioctl(fd, FS_IOC_FIEMAP, report) < 0 && errno == EFBIG);
    report->fm_start = 0;
    report->fm_extent_count = UINT32_MAX;
    REQUIRE(ioctl(fd, FS_IOC_FIEMAP, report) < 0 && errno == EINVAL);
    REQUIRE(!fsetxattr(fd, "user.report", "metadata", 8, 0));
    report->fm_extent_count = 1;
    report->fm_length = FIEMAP_MAX_OFFSET;
    report->fm_flags = FIEMAP_FLAG_XATTR;
    REQUIRE(!ioctl(fd, FS_IOC_FIEMAP, report) && report->fm_mapped_extents == 1);
    REQUIRE(report->fm_extents[0].fe_flags & FIEMAP_EXTENT_LAST);
    REQUIRE(!close(limited) && !close(fd) && !unlink("/mnt/work/report"));
    puts("userspace: FIEMAP ownership, sparse ranges, pagination, flags and attributes passed");
}

// Change data policy with open descriptions, pending ordinary writes
// and a live shared mapping. Repeated faults must select the new route.
void journal_flag_tests() {
    const char* path = "/mnt/work/mixed-log";
    const int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    const int peer = open("/mnt/work/mixed-home", O_CREAT | O_EXCL | O_RDWR, 0600);
    constexpr size_t span = 65 * 4096, length = span - 23;
    auto* data = static_cast<char*>(malloc(length));
    REQUIRE(fd >= 0 && peer >= 0 && data);
    memset(data, 'a', length);
    REQUIRE(write(fd, data, length) == long(length));
    auto* view = static_cast<char*>(mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    REQUIRE(view != MAP_FAILED);
    for (int i = 0; i < 3; ++i) {
        view[3] = '1' + i;
        uint32_t flags = i == 1 ? 0 : FS_JOURNAL_DATA_FL;
        REQUIRE(!ioctl(fd, FS_IOC_SETFLAGS, &flags));
        uint32_t observed;
        REQUIRE(!ioctl(fd, FS_IOC_GETFLAGS, &observed));
        REQUIRE((observed & FS_JOURNAL_DATA_FL) == flags && view[3] == '1' + i);
        memset(data, 'D' + i, length);
        REQUIRE(pwrite(peer, data, length, 0) == long(length));
        for (size_t at = 0; at < length; at += 4096)
            view[at + 57] = 'k' + i;
        view[length - 1] = 'x' + i;
        REQUIRE(pwrite(fd, "end", 3, 4095) == 3);
        REQUIRE(!msync(view, span, MS_SYNC));
        REQUIRE(!fsync(peer));
    }
    REQUIRE(!munmap(view, span) && !close(fd) && !close(peer));
    free(data);
    puts("userspace: per-inode data journal, policy transitions and mixed writeback passed");
}

void file_flag_tests(bool extents) {
    const char* path = "/mnt/work/file-flags";
    const auto fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    const auto control = open(path, O_RDONLY);
    uint32_t flags = 0, generation = 0;
    REQUIRE(fd >= 0 && control >= 0 && write(fd, "base", 4) == 4);
    REQUIRE(!ioctl(control, FS_IOC_GETFLAGS, &flags));
    REQUIRE(bool(flags & FS_EXTENT_FL) == extents);
    REQUIRE(!ioctl(control, FS_IOC_GETVERSION, &generation));
    const auto limited = dup(control);
    REQUIRE(limited >= 0 && !tunix_fd_rights_limit(limited, TU_RIGHT_IOCTL));
    REQUIRE(ioctl(limited, FS_IOC_GETFLAGS, &flags) == -1 && errno == EPERM);
    REQUIRE(ioctl(limited, FS_IOC_SETFLAGS, &flags) == -1 && errno == EPERM);
    REQUIRE(!close(limited));

    if (extents)
        journal_flag_tests();
    else {
        uint32_t unsupported = FS_JOURNAL_DATA_FL;
        REQUIRE(ioctl(control, FS_IOC_SETFLAGS, &unsupported) == -1 && errno == ENOTSUP);
    }
    // Closing fd leaves a writable description behind in the mapping.
    flags |= FS_IMMUTABLE_FL;
    void* addr = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    REQUIRE(addr != MAP_FAILED && !close(fd));
    REQUIRE(ioctl(control, FS_IOC_SETFLAGS, &flags) == -1 && errno == EBUSY);
    REQUIRE(!munmap(addr, 4096));
    // A file-backed VMA releases its final description in the file reaper,
    // outside VM topology. Only retry a definite admission refusal.
    for (unsigned attempt = 0; ioctl(control, FS_IOC_SETFLAGS, &flags); ++attempt) {
        REQUIRE(errno == EBUSY && attempt < 1000);
        const timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    }
    REQUIRE(open(path, O_RDWR) == -1 && errno == EPERM);
    REQUIRE(open(path, O_WRONLY | O_TRUNC) == -1 && errno == EPERM);
    REQUIRE(chmod(path, 0664) == -1 && errno == EPERM);
    REQUIRE(link(path, "/mnt/work/file-alias") == -1 && errno == EPERM);
    REQUIRE(setxattr(path, "user.a", "x", 1, 0) == -1 && errno == EPERM);
    REQUIRE(unlink(path) == -1 && errno == EPERM);
    REQUIRE(rename(path, "/mnt/work/file-alias") == -1 && errno == EPERM);
    flags |= FS_NODUMP_FL;
    REQUIRE(ioctl(control, FS_IOC_SETFLAGS, &flags) == -1 && errno == EPERM);
    flags = FS_APPEND_FL;
    REQUIRE(!ioctl(control, FS_IOC_SETFLAGS, &flags));
    REQUIRE(open(path, O_RDWR) == -1 && errno == EPERM);
    REQUIRE(open(path, O_RDWR | O_APPEND | O_TRUNC) == -1 && errno == EPERM);
    const auto appender = open(path, O_RDWR | O_APPEND);
    REQUIRE(appender >= 0 && write(appender, "+", 1) == 1);
    REQUIRE(ftruncate(appender, 0) == -1 && errno == EPERM);
    REQUIRE(fcntl(appender, F_SETFL, 0) == -1 && errno == EPERM);
    REQUIRE(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, appender, 0) == MAP_FAILED);
    REQUIRE(pwrite(appender, "-", 1, 0) == -1 && errno == EPERM);
    REQUIRE(!close(appender));
    char text[5];
    REQUIRE(pread(control, text, 5, 0) == 5 && !memcmp(text, "base+", 5));
    uint32_t version;
    REQUIRE(!ioctl(control, FS_IOC_GETVERSION, &version) && version == generation);
    flags = FS_NOATIME_FL | FS_NODUMP_FL;
    REQUIRE(!ioctl(control, FS_IOC_SETFLAGS, &flags));
    REQUIRE(!ioctl(control, FS_IOC_GETFLAGS, &flags));
    REQUIRE(flags == (FS_NOATIME_FL | FS_NODUMP_FL | (extents ? FS_EXTENT_FL : 0)));
    REQUIRE(!unlink(path) && !close(control));

    const char* directory = "/mnt/work/append-dir";
    const char* child = "/mnt/work/append-dir/child";
    REQUIRE(!mkdir(directory, 0700));
    const auto dir = open(directory, O_DIRECTORY | O_RDONLY);
    flags = FS_APPEND_FL | FS_NODUMP_FL | FS_DIRSYNC_FL | FS_SYNC_FL;
    REQUIRE(dir >= 0 && !ioctl(dir, FS_IOC_SETFLAGS, &flags));
    const auto created = open(child, O_CREAT | O_EXCL | O_RDWR, 0600);
    REQUIRE(created >= 0 && !ioctl(created, FS_IOC_GETFLAGS, &flags));
    REQUIRE((flags & FS_NODUMP_FL) && (flags & FS_SYNC_FL));
    REQUIRE(!(flags & (FS_APPEND_FL | FS_DIRSYNC_FL)));
    flags |= FS_DIRSYNC_FL;
    REQUIRE(ioctl(created, FS_IOC_SETFLAGS, &flags) == -1 && errno == EINVAL);
    REQUIRE(write(created, "base", 4) == 4 && !posix_fallocate(created, 512, 4096));
    REQUIRE(!ftruncate(created, 2) && pwrite(created, "!!", 2, 0) == 2);
    REQUIRE(!close(created));
    REQUIRE(unlink(child) == -1 && errno == EPERM);
    flags = 0;
    REQUIRE(!ioctl(dir, FS_IOC_SETFLAGS, &flags));
    REQUIRE(!unlink(child) && !close(dir) && !rmdir(directory));
    puts("userspace: inode flags, append-only I/O and immutable writer exclusion passed");
}

void file_allocation_tests() {
    constexpr off_t page = 4096;
    constexpr off_t marker = 13 * page + 1024;
    constexpr off_t start = 2 * page + 13;
    constexpr off_t end = 50 * page - 51;
    const char* path = "/mnt/work/reserved";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR | O_APPEND, 0600);
    REQUIRE(fd >= 0);
    REQUIRE(lseek(fd, 0, SEEK_HOLE) == -1 && errno == ENXIO);
    REQUIRE(!ftruncate(fd, marker) && write(fd, "X", 1) == 1);
    struct stat sparse{};
    REQUIRE(!fstat(fd, &sparse));
    const auto data_at = marker / sparse.st_blksize * sparse.st_blksize;
    REQUIRE(lseek(fd, 3, SEEK_HOLE) == 3 && lseek(fd, 0, SEEK_DATA) == data_at);
    REQUIRE(lseek(fd, marker, SEEK_HOLE) == marker + 1);
    REQUIRE(lseek(fd, marker + 1, SEEK_DATA) == -1 && errno == ENXIO);
    REQUIRE(lseek(fd, -1, SEEK_HOLE) == -1 && errno == ENXIO);
    REQUIRE(lseek(fd, 0, SEEK_CUR) == marker + 1);
    REQUIRE(lseek(fd, 7, SEEK_SET) == 7);
    auto* data =
        static_cast<char*>(mmap(nullptr, 14 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    REQUIRE(data != MAP_FAILED && data[marker] == 'X' && data[13 * page] == 0);
    data[marker] = 'Y';
    struct stat before{}, after{};
    REQUIRE(!fstat(fd, &before));
    errno = EDOM;
    REQUIRE(!posix_fallocate(fd, 13 * page, 1024) && errno == EDOM);
    REQUIRE(!fstat(fd, &after) && after.st_size == before.st_size && data[marker] == 'Y');
    REQUIRE(!posix_fallocate(fd, start, end - start));
    REQUIRE(lseek(fd, 0, SEEK_CUR) == 7);
    REQUIRE(!fstat(fd, &after) && after.st_size == end);
    const auto block = after.st_blksize;
    // Ext2 needs one indirect block here. Ext4 overhead varies with actual
    // fragmentation. The host verifies every logical extent and tree block.
    struct statvfs fs{};
    REQUIRE(!fstatvfs(fd, &fs));
    const bool extents = !strcmp(fs.f_fstypename, "ext4");
    REQUIRE(extents || !strcmp(fs.f_fstypename, "ext2"));
    const auto touched = (end - 1) / block - start / block + 1;
    if (extents) {
        REQUIRE(after.st_blocks >= touched * (block / 512));
    } else
        REQUIRE(after.st_blocks == (touched + 1) * (block / 512));
    REQUIRE(data[marker] == 'Y' && data[13 * page] == 0 && data[2 * page] == 0);
    if (extents) {
        REQUIRE(lseek(fd, start, SEEK_HOLE) == start);
        REQUIRE(lseek(fd, start, SEEK_DATA) >= 13 * page);
    }
    data[start] = 'A';
    REQUIRE(lseek(fd, start, SEEK_DATA) == start);
    REQUIRE(!posix_fallocate(fd, start, end - start));
    REQUIRE(data[start] == 'A' && data[marker] == 'Y');
    REQUIRE(posix_fallocate(fd, -1, 1) == EINVAL && posix_fallocate(fd, 0, 0) == EINVAL);
    REQUIRE(posix_fallocate(fd, INT64_MAX, 1) == EFBIG);
    REQUIRE(posix_fallocate(fd, INT64_MAX - 1, 1) == EFBIG);
    if (extents) {
        // Converting a reservation can split a leaf and grow the tree.
        REQUIRE(!fstat(fd, &after));
        printf("extent allocation: sectors=%llu\n", (unsigned long long)after.st_blocks);
    }
    REQUIRE(!msync(data, 14 * page, MS_SYNC) && !munmap(data, 14 * page));
    REQUIRE(!fsync(fd) && !close(fd));
    fd = open(path, O_RDONLY);
    REQUIRE(fd >= 0 && posix_fallocate(fd, 0, 1) == EBADF);
    REQUIRE(lseek(fd, 0, SEEK_DATA) == 2 * page);
    REQUIRE(lseek(fd, end, SEEK_HOLE) == -1 && errno == ENXIO);
    REQUIRE(!fstat(fd, &after) && after.st_size == end);
    char byte = 1;
    REQUIRE(pread(fd, &byte, 1, 0) == 1 && byte == 0);
    REQUIRE(pread(fd, &byte, 1, end - 1) == 1 && byte == 0);
    REQUIRE(!close(fd));
    int pipefd[2];
    REQUIRE(!pipe(pipefd) && posix_fallocate(pipefd[1], 0, 1) == ESPIPE);
    REQUIRE(!close(pipefd[0]) && !close(pipefd[1]));
    file_flag_tests(extents);
    privilege_drop_tests();
    extent_report_tests(extents);
    if (extents) {
        extent_range_tests();
        resident_transfer_tests();
        mapped_window_tests();
    }
    puts("userspace: ext2 POSIX allocation, shared cache and EOF passed");
}

void asynchronous_file_tests() {
    const char* path = "/mnt/work/aio";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR | O_APPEND, 0600);
    REQUIRE(fd >= 0);
    sigset_t mask{}, saved{};
    REQUIRE(!sigemptyset(&mask) && !sigaddset(&mask, SIGRTMIN + 2));
    REQUIRE(!pthread_sigmask(SIG_BLOCK, &mask, &saved));
    char payload[] = "queued";
    aiocb first{}, second{}, sync{};
    first.aio_fildes = fd;
    first.aio_buf = payload;
    first.aio_offset = -1; // Appends ignore the control block offset.
    first.aio_nbytes = 3;
    first.aio_sigevent.sigev_notify = SIGEV_NONE;
    second = first;
    second.aio_buf = payload + 3;
    second.aio_sigevent.sigev_notify = SIGEV_SIGNAL;
    second.aio_sigevent.sigev_signo = SIGRTMIN + 2;
    second.aio_sigevent.sigev_value.sival_int = 413;
    sync.aio_fildes = fd;
    sync.aio_sigevent.sigev_notify = SIGEV_NONE;

    REQUIRE(!aio_write(&first) && !aio_write(&second) && !aio_fsync(O_DSYNC, &sync));
    REQUIRE(!close(fd)); // The worker still owns the original description.
    fd = open(path, O_RDONLY);
    REQUIRE(fd >= 0 && aio_cancel(fd, nullptr) == AIO_ALLDONE);
    const aiocb* list[]{nullptr, &sync};
    const timespec deadline{5, 0};
    REQUIRE(!aio_suspend(list, 2, &deadline));
    REQUIRE(!aio_error(&sync) && aio_return(&sync) == 0);
    REQUIRE(!aio_error(&first) && aio_return(&first) == 3);
    REQUIRE(!aio_error(&second) && aio_return(&second) == 3);
    REQUIRE(aio_return(&second) == -1 && errno == EINVAL);
    siginfo_t info{};
    REQUIRE(sigtimedwait(&mask, &info, &deadline) == SIGRTMIN + 2 && info.si_code == SI_ASYNCIO &&
            info.si_value.sival_int == 413);
    REQUIRE(!pthread_sigmask(SIG_SETMASK, &saved, nullptr));

    auto* target = static_cast<char*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
    REQUIRE(target != MAP_FAILED);
    first.aio_fildes = fd;
    first.aio_buf = target;
    first.aio_offset = 0;
    first.aio_nbytes = 6;
    REQUIRE(!aio_read(&first));
    const auto child = fork();
    REQUIRE(child >= 0);
    if (!child) {
        REQUIRE(aio_error(&first) == -1 && errno == EINVAL);
        _exit(0);
    }
    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    list[1] = &first;
    REQUIRE(!aio_suspend(list, 2, &deadline) && aio_return(&first) == 6);
    REQUIRE(!memcmp(target, payload, 6) && lseek(fd, 0, SEEK_CUR) == 0);
    REQUIRE(!mprotect(target, 4096, PROT_READ));
    REQUIRE(!aio_read(&first) && !aio_suspend(list, 2, &deadline));
    REQUIRE(aio_error(&first) == EFAULT && aio_return(&first) == -1 && errno == EFAULT);
    REQUIRE(!munmap(target, 4096));

    // List admission must roll back before publishing any jobs on a duplicate.
    char digits[96]{};
    aiocb batch[96]{};
    aiocb* requests[98]{};
    aiocb nop{};
    nop.aio_lio_opcode = LIO_NOP;
    requests[1] = &nop;
    for (unsigned i = 0; i < 96; ++i) {
        batch[i] = first;
        batch[i].aio_lio_opcode = LIO_READ;
        batch[i].aio_buf = digits + i;
        batch[i].aio_offset = i % 6;
        batch[i].aio_nbytes = 1;
        requests[i + 2] = &batch[i];
    }
    aiocb* duplicates[]{&batch[0], &batch[0]};
    REQUIRE(lio_listio(LIO_NOWAIT, duplicates, 2, nullptr) == -1 && errno == EBUSY);
    REQUIRE(aio_error(&batch[0]) == -1 && errno == EINVAL);
    auto now = [] {
        timespec stamp{};
        REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &stamp));
        return uint64_t(stamp.tv_sec) * 1000000000 + stamp.tv_nsec;
    };
    const auto started = now();
    REQUIRE(!lio_listio(LIO_WAIT, requests, 98, nullptr));
    for (unsigned i = 0; i < 96; ++i)
        REQUIRE(!aio_error(&batch[i]) && aio_return(&batch[i]) == 1 && digits[i] == payload[i % 6]);
    const auto async_ns = now() - started;
    const auto serial_start = now();
    for (unsigned i = 0; i < 96; ++i)
        REQUIRE(pread(fd, &digits[i], 1, i % 6) == 1 && digits[i] == payload[i % 6]);
    printf("aio: cached 1-byte reads count=96 list_ns=%llu serial_ns=%llu\n",
           static_cast<unsigned long long>(async_ns),
           static_cast<unsigned long long>(now() - serial_start));

    int callback_called = 0;
    sigevent group{};
    group.sigev_notify = SIGEV_THREAD;
    group.sigev_value.sival_ptr = &callback_called;
    group.sigev_notify_function = [](sigval value) {
        __atomic_store_n(static_cast<int*>(value.sival_ptr), 1, __ATOMIC_RELEASE);
    };
    REQUIRE(!lio_listio(LIO_NOWAIT, requests, 98, &group));
    const auto canceled = aio_cancel(fd, &batch[95]);
    REQUIRE(canceled == AIO_CANCELED || canceled == AIO_NOTCANCELED || canceled == AIO_ALLDONE);
    const timespec tick{0, 1000000};
    for (unsigned i = 0; i < 5000 && !__atomic_load_n(&callback_called, __ATOMIC_ACQUIRE); ++i)
        nanosleep(&tick, nullptr);
    REQUIRE(__atomic_load_n(&callback_called, __ATOMIC_ACQUIRE));
    for (unsigned i = 0; i < 96; ++i) {
        if (i == 95 && canceled == AIO_CANCELED)
            REQUIRE(aio_error(&batch[i]) == ECANCELED && aio_return(&batch[i]) == -1 &&
                    errno == ECANCELED);
        else
            REQUIRE(!aio_error(&batch[i]) && aio_return(&batch[i]) == 1);
    }
    const auto replacing = fork();
    REQUIRE(replacing >= 0);
    if (!replacing) {
        char buffer[6];
        const tunix_aio_request job{0x12345, uintptr_t(buffer), sizeof(buffer),       0,
                                    fd,      TU_AIO_READ,       {0, TU_SIGEV_NONE, 0}};
        REQUIRE(!tunix_syscall6(TU_AIO, TU_AIO_SUBMIT, uintptr_t(&job), 1, 0, 0, 0));
        execl("/bin/child", "child", "aio-exec", static_cast<char*>(nullptr));
        _exit(91);
    }
    REQUIRE(waitpid(replacing, &status, 0) == replacing && WIFEXITED(status) &&
            !WEXITSTATUS(status));
    REQUIRE(!tunix_fd_rights_limit(fd, TU_RIGHT_READ));
    REQUIRE(aio_read(&first) == -1 && errno == EPERM);
    REQUIRE(!close(fd) && !unlink(path));
    puts("userspace: POSIX asynchronous file I/O passed");
}

struct Appender {
    int fd;
    unsigned id;
    bool failed = false;
};

void* append(void* pointer) {
    auto& a = *static_cast<Appender*>(pointer);
    for (unsigned i = 0; i < 24; ++i) {
        const uint32_t record[2]{a.id, i};
        if (write(a.fd, record, sizeof(record)) != sizeof(record)) {
            a.failed = true;
            break;
        }
        const auto position = lseek(a.fd, 0, SEEK_CUR);
        if (position < 8 || position % 8) {
            a.failed = true;
            break;
        }
    }
    return nullptr;
}
}

extern "C" void filesystem_tests() {
    // Model TLS record writes: most appends straddle the previous dirty EOF
    // page. This also crosses changing sub-page ownership on 1/2-KiB ext2.
    {
        int fd = open("/mnt/append-tail-test", O_CREAT | O_EXCL | O_RDWR, 0600);
        REQUIRE(fd >= 0);
        static uint8_t block[8000];
        for (unsigned pass = 0; pass < 7; ++pass) {
            for (unsigned i = 0; i < sizeof(block); ++i)
                block[i] = uint8_t(3 * i + pass);
            REQUIRE(write(fd, block, sizeof(block)) == ssize_t(sizeof(block)));
        }
        REQUIRE(!fsync(fd));
        REQUIRE(!posix_fadvise(fd, 4096, 16000, POSIX_FADV_WILLNEED));
        auto* view =
            static_cast<const unsigned char*>(mmap(nullptr, 8192, PROT_READ, MAP_PRIVATE, fd, 0));
        REQUIRE(view != MAP_FAILED &&
                !posix_madvise(const_cast<unsigned char*>(view), 8192, POSIX_MADV_WILLNEED));
        REQUIRE(view[4097] == uint8_t(3 * 4097) && !munmap(const_cast<unsigned char*>(view), 8192));
        REQUIRE(!posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL));
        for (unsigned pass = 0; pass < 7; ++pass) {
            if (pass == 3)
                REQUIRE(!posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM));
            REQUIRE(pread(fd, block, sizeof(block), pass * sizeof(block)) ==
                    ssize_t(sizeof(block)));
            for (unsigned i = 0; i < sizeof(block); ++i)
                REQUIRE(block[i] == uint8_t(3 * i + pass));
        }
        REQUIRE(!close(fd) && !unlink("/mnt/append-tail-test"));
    }

    timespec now;
    REQUIRE(!clock_gettime(CLOCK_REALTIME, &now) && now.tv_sec > 1700000000);
    REQUIRE(time(nullptr) >= now.tv_sec);
    const mode_t previous = umask(0027);
    REQUIRE(!mkdir("/mnt/work", 0777));
    lockf_test();
    flock_test();
    file_size_limit_test(true);
    REQUIRE(mkdir("/mnt/work/./", 0777) == -1 && errno == EEXIST);
    REQUIRE(mkdir("/mnt/work/..", 0777) == -1 && errno == EEXIST);
    REQUIRE(mkdir("/", 0777) == -1 && errno == EEXIST);
    REQUIRE(mkdir("/mnt/work/missing/.", 0777) == -1 && errno == ENOENT);
    struct stat status;
    REQUIRE(!stat("/mnt/work", &status) && (status.st_mode & 0777) == 0750 &&
            status.st_mtime >= now.tv_sec);
    int synchronous = open("/mnt/work/synchronous", O_CREAT | O_RDWR | O_SYNC, 0600);
    REQUIRE(synchronous >= 0 && (fcntl(synchronous, F_GETFL) & O_SYNC) == O_SYNC);
    REQUIRE(!fcntl(synchronous, F_SETFL, O_RDWR | O_APPEND));
    REQUIRE((fcntl(synchronous, F_GETFL) & O_SYNC) == O_SYNC);
    REQUIRE(write(synchronous, "x", 1) == 1 && pwrite(synchronous, "y", 1, 0) == 1);
    REQUIRE(!fdatasync(synchronous) && !close(synchronous) && !unlink("/mnt/work/synchronous"));
    // Establish the namespace first, then exercise data-only growth, sparse
    // metadata dependencies and a shared description through dup.
    int data_sync = open("/mnt/work/data-sync", O_CREAT | O_RDWR | O_DSYNC, 0600);
    int peer_sync = open("/mnt/work/peer-sync", O_CREAT | O_RDWR, 0600);
    int sync_parent = open("/mnt/work", O_RDONLY | O_DIRECTORY);
    REQUIRE(data_sync >= 0 && peer_sync >= 0 && sync_parent >= 0 && !fsync(sync_parent));
    REQUIRE((fcntl(data_sync, F_GETFL) & O_SYNC) == O_DSYNC);
    REQUIRE(pwrite(peer_sync, "neighbor", 8, 8192) == 8);
    REQUIRE(pwrite(data_sync, "tail", 4, 16384) == 4);
    int duplicate_sync = dup(data_sync);
    REQUIRE(duplicate_sync >= 0 && !fdatasync(duplicate_sync));
    REQUIRE(!fstat(data_sync, &status) && status.st_size == 16388);
    char sparse_sync[8];
    REQUIRE(pread(duplicate_sync, sparse_sync, 8, 16380) == 8);
    REQUIRE(!memcmp(sparse_sync, "\0\0\0\0tail", 8));
    auto* sync_buffer = static_cast<char*>(malloc(128 * 1024));
    REQUIRE(sync_buffer);
    memset(sync_buffer, 0x5d, 128 * 1024);
    REQUIRE(pwrite(data_sync, sync_buffer, 128 * 1024, 0) == 128 * 1024);
    REQUIRE(pread(duplicate_sync, sparse_sync, 1, 128 * 1024 - 1) == 1 && sparse_sync[0] == 0x5d);
    free(sync_buffer);
    REQUIRE(!ftruncate(data_sync, 3) && !fdatasync(data_sync));
    REQUIRE(!fsync(peer_sync) && !close(duplicate_sync) && !close(data_sync) && !close(peer_sync));
    REQUIRE(!unlink("/mnt/work/data-sync") && !unlink("/mnt/work/peer-sync"));
    REQUIRE(!fsync(sync_parent) && !close(sync_parent));
    puts("userspace: data-only sparse growth, duplicate sync and truncate dependencies passed");
    int fd = open("/mnt/work/file", O_CREAT | O_EXCL | O_RDWR, 0666);
    REQUIRE(fd >= 0 && !fstat(fd, &status) && (status.st_mode & 0777) == 0640);
    REQUIRE(open("/mnt/work/file", O_CREAT | O_EXCL | O_WRONLY, 0600) == -1 && errno == EEXIST);
    REQUIRE(write(fd, "hello", 5) == 5);
    char vectored_bytes[5]{};
    iovec written[]{{const_cast<char*>("he"), 2}, {const_cast<char*>("llo"), 3}};
    iovec readback[]{{vectored_bytes, 1}, {vectored_bytes + 1, 4}};
    REQUIRE(pwritev(fd, written, 2, 0) == 5 && lseek(fd, 0, SEEK_CUR) == 5);
    REQUIRE(preadv(fd, readback, 2, 0) == 5 && !memcmp(vectored_bytes, "hello", 5) &&
            lseek(fd, 0, SEEK_CUR) == 5);
    REQUIRE(preadv(fd, readback, 2, -1) == -1 && errno == EINVAL);
    puts("userspace: positioned vector disk I/O and shared-offset preservation passed");
    REQUIRE(pwrite(fd, "!", 1, 8192) == 1 && lseek(fd, 0, SEEK_CUR) == 5);
    char bytes[32]{};
    REQUIRE(pread(fd, bytes, 5, 0) == 5 && !memcmp(bytes, "hello", 5));
    REQUIRE(pread(fd, bytes, 32, 5000) == 32);
    for (auto c : bytes)
        REQUIRE(!c);
    REQUIRE(!ftruncate(fd, 3) && !ftruncate(fd, 100));
    REQUIRE(pread(fd, bytes, 10, 0) == 10 && !memcmp(bytes, "hel", 3));
    for (unsigned i = 3; i < 10; ++i)
        REQUIRE(!bytes[i]);
    REQUIRE(!fchmod(fd, 06750) && !fchown(fd, 70001, 80001));
    REQUIRE(!fstat(fd, &status) && status.st_uid == 70001 && status.st_gid == 80001 &&
            !(status.st_mode & 06000));
    const timespec times[2]{{1234567890, 0}, {1234567891, 999}};
    REQUIRE(!utimensat(AT_FDCWD, "/mnt/work/file", times, 0));
    REQUIRE(!futimens(fd, times));
    REQUIRE(!fstat(fd, &status) && status.st_atime == 1234567890 && status.st_mtime == 1234567891);
    struct statvfs version{};
    REQUIRE(!fstatvfs(fd, &version));
    if (!strcmp(version.f_fstypename, "ext4")) {
        REQUIRE(status.st_mtim.tv_nsec == 999);
        timespec epochs[2]{{-1, 123456789}, {INT64_C(8589934592), 876543210}};
        REQUIRE(!futimens(fd, epochs) && !fstat(fd, &status));
        REQUIRE(status.st_atime == -1 && status.st_atim.tv_nsec == 123456789);
        REQUIRE(status.st_mtime == epochs[1].tv_sec && status.st_mtim.tv_nsec == 876543210);
        epochs[1].tv_sec = INT64_C(15032385536);
        REQUIRE(futimens(fd, epochs) == -1 && errno == EOVERFLOW);
        REQUIRE(!fstat(fd, &status) && status.st_mtime == INT64_C(8589934592));
        REQUIRE(!futimens(fd, times));
        puts("userspace: ext4 timestamp epochs, nanoseconds and overflow rollback passed");
    }
    {
        const char* path = "/mnt/work/file";
        constexpr char name[] = "user.color";
        const char value[] = {'a', 0, 'b'};
        REQUIRE(setxattr(path, "security.selinux", value, sizeof(value), 0) == -1 &&
                errno == ENOTSUP);
        REQUIRE(setxattr(path, "user.", value, 0, 0) == -1 && errno == EINVAL);
        REQUIRE(fsetxattr(fd, name, value, sizeof(value), XATTR_REPLACE) == -1 && errno == ENODATA);
        REQUIRE(!setxattr(path, name, value, sizeof(value), XATTR_CREATE));
        REQUIRE(fsetxattr(fd, name, nullptr, 0, XATTR_CREATE) == -1 && errno == EEXIST);
        REQUIRE(fgetxattr(fd, name, nullptr, 0) == 3);
        REQUIRE(getxattr(path, name, bytes, 2) == -1 && errno == ERANGE);
        REQUIRE(getxattr(path, name, bytes, 3) == 3 && !memcmp(value, bytes, 3));
        REQUIRE(flistxattr(fd, nullptr, 0) == sizeof(name));
        REQUIRE(listxattr(path, bytes, sizeof(bytes)) == sizeof(name) && !strcmp(bytes, name));
        REQUIRE(flistxattr(fd, bytes, 3) == -1 && errno == ERANGE);
        REQUIRE(!fsetxattr(fd, name, nullptr, 0, XATTR_REPLACE));
        REQUIRE(!fgetxattr(fd, name, nullptr, 0));
        REQUIRE(!fremovexattr(fd, name) && !flistxattr(fd, nullptr, 0));
        REQUIRE(removexattr(path, name) == -1 && errno == ENODATA);
        // A bad copy may not install anything, even when the descriptor is privileged.
        REQUIRE(fsetxattr(fd, name, nullptr, 100, 0) == -1 && errno == EFAULT);
        REQUIRE(!flistxattr(fd, nullptr, 0));
        const auto confined = dup(fd);
        REQUIRE(confined >= 0 && !tunix_fd_rights_limit(confined, TU_RIGHT_READ));
        REQUIRE(fgetxattr(confined, name, nullptr, 0) == -1 && errno == EPERM);
        REQUIRE(fsetxattr(confined, name, value, 3, 0) == -1 && errno == EPERM);
        REQUIRE(!close(confined));
        REQUIRE(!fsetxattr(fd, name, value, 3, 0));
    }
    REQUIRE(!link("/mnt/work/file", "/mnt/work/hard") && !fstat(fd, &status) &&
            status.st_nlink == 2);
    REQUIRE(getxattr("/mnt/work/hard", "user.color", bytes, sizeof(bytes)) == 3);
    REQUIRE(!unlink("/mnt/work/file") && !unlink("/mnt/work/hard"));
    REQUIRE(fgetxattr(fd, "user.color", bytes, sizeof(bytes)) == 3);
    REQUIRE(!fremovexattr(fd, "user.color"));
    REQUIRE(!fstat(fd, &status) && status.st_nlink == 0);
    REQUIRE(pwrite(fd, "open", 4, 0) == 4 && pread(fd, bytes, 4, 0) == 4 &&
            !memcmp(bytes, "open", 4));
    REQUIRE(!fsync(fd) && !close(fd));
    REQUIRE(!symlink("created", "/mnt/work/dangling"));
    fd = open("/mnt/work/dangling", O_CREAT | O_RDWR, 0600);
    REQUIRE(fd >= 0 && !close(fd) && !stat("/mnt/work/created", &status));
    REQUIRE(readlink("/mnt/work/dangling", bytes, 3) == 3 && !memcmp(bytes, "cre", 3));
    char canonical[4096];
    REQUIRE(realpath("/mnt/work/dangling", canonical) && !strcmp(canonical, "/mnt/work/created"));
    REQUIRE(!setxattr("/mnt/work/dangling", "user.mark", "live", 4, 0));
    REQUIRE(lgetxattr("/mnt/work/dangling", "user.mark", bytes, 4) == -1 && errno == ENODATA);
    REQUIRE(lsetxattr("/mnt/work/dangling", "user.mark", bytes, 4, 0) == -1 && errno == EPERM);
    REQUIRE(getxattr("/mnt/work/created", "user.mark", bytes, 4) == 4 && !memcmp(bytes, "live", 4));
    REQUIRE(!symlink("/mnt/work", "/mnt/work/absolute"));
    REQUIRE(realpath("/mnt/work/absolute/../work/dangling", canonical) &&
            !strcmp(canonical, "/mnt/work/created"));
    // Both the supplied name and each link target fit PATH_MAX. Following the
    // nested targets and their stacked suffixes exceeds it.
    char link_target[4097], supplied[3672];
    REQUIRE(!stat("/mnt/work", &status));
    const size_t block_bytes = status.st_blksize;
    REQUIRE(block_bytes >= 1024 && block_bytes < sizeof(link_target));
    memset(link_target, 'a', block_bytes);
    link_target[block_bytes] = 0;
    REQUIRE(symlink(link_target, "/mnt/work/oversized") == -1 && errno == ENAMETOOLONG);
    link_target[block_bytes - 1] = 0;
    REQUIRE(!symlink(link_target, "/mnt/work/maximum"));
    REQUIRE(!lstat("/mnt/work/maximum", &status) && size_t(status.st_size) == block_bytes - 1);
    REQUIRE(!unlink("/mnt/work/maximum"));

    memset(link_target, '.', sizeof(link_target));
    constexpr size_t padding = 3600, target_padding = 900;
    for (size_t i = 1; i < target_padding; i += 2)
        link_target[i] = '/';
    link_target[target_padding] = 0;
    REQUIRE(!symlink(link_target, "/mnt/work/inner"));
    memcpy(link_target + target_padding, "inner/.", sizeof("inner/."));
    REQUIRE(!symlink(link_target, "/mnt/work/outer"));
    strcpy(supplied, "/mnt/work/outer/");
    const size_t prefix = strlen(supplied);
    for (size_t i = 0; i < padding; i += 2) {
        supplied[prefix + i] = '.';
        supplied[prefix + i + 1] = '/';
    }
    strcpy(supplied + prefix + padding, "dangling");
    REQUIRE(!lstat(supplied, &status) && S_ISLNK(status.st_mode));
    REQUIRE(!stat(supplied, &status) && S_ISREG(status.st_mode));
    REQUIRE(!unlink("/mnt/work/outer") && !unlink("/mnt/work/inner"));
    puts("userspace: nested symlink expansion beyond PATH_MAX passed");
    REQUIRE(!symlink("loop", "/mnt/work/loop"));
    REQUIRE(!realpath("/mnt/work/loop", canonical) && errno == ELOOP);
    REQUIRE(!unlink("/mnt/work/loop"));
    REQUIRE(!symlink("absent", "/mnt/work/broken"));
    REQUIRE(!realpath("/mnt/work/broken", canonical) && errno == ENOENT);
    glob_t paths{};
    REQUIRE(!glob("/mnt/work/brok*", 0, nullptr, &paths) && paths.gl_pathc == 1);
    globfree(&paths);
    REQUIRE(glob("/mnt/work/brok*/", 0, nullptr, &paths) == GLOB_NOMATCH);
    REQUIRE(!glob("/mnt/work/absol*/", GLOB_MARK, nullptr, &paths) && paths.gl_pathc == 1 &&
            !strcmp(paths.gl_pathv[0], "/mnt/work/absolute/"));
    globfree(&paths);
    REQUIRE(!unlink("/mnt/work/broken") && !unlink("/mnt/work/absolute"));
    fd = open("/mnt/work/literal*", O_CREAT | O_WRONLY, 0600);
    REQUIRE(fd >= 0 && !close(fd));
    REQUIRE(!glob("/mnt/work/literal\\*", 0, nullptr, &paths) && paths.gl_pathc == 1 &&
            !strcmp(paths.gl_pathv[0], "/mnt/work/literal*"));
    globfree(&paths);
    REQUIRE(!unlink("/mnt/work/literal*"));
    struct dirent** selected = nullptr;
    const auto selected_count = scandir(
        "/mnt/work", &selected,
        [](const struct dirent* entry) -> int { return !strcmp(entry->d_name, "created"); },
        alphasort);
    REQUIRE(selected_count == 1 && !strcmp(selected[0]->d_name, "created"));
    free(selected[0]);
    free(selected);
    puts("userspace: libc disk paths, symlinks, glob and scandir passed");

    REQUIRE(!mkdir("/mnt/work/old", 0700) && !chdir("/mnt/work/old"));
    REQUIRE(!rename("/mnt/work/old", "/mnt/work/new"));
    char cwd[128];
    REQUIRE(getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, "/mnt/work/new"));
    REQUIRE(!chdir("/") && !rmdir("/mnt/work/new"));
    REQUIRE(rmdir("/mnt/work") == -1 && errno == ENOTEMPTY);
    REQUIRE(!unlink("/mnt/work/dangling") && !unlink("/mnt/work/created"));
    fd = open("/mnt/work/image", O_CREAT | O_RDWR, 0700);
    REQUIRE(fd >= 0 && write(fd, "snapshot", 8) == 8);
    REQUIRE(open("/mnt/work/image", O_TUNIX_IMAGE) == -1 && errno == ETXTBSY);
    REQUIRE(!close(fd));
    const int image = open("/mnt/work/image", O_TUNIX_IMAGE);
    REQUIRE(image >= 0);
    REQUIRE(open("/mnt/work/image", O_WRONLY) == -1 && errno == ETXTBSY);
    REQUIRE(read(image, bytes, 8) == 8 && !memcmp(bytes, "snapshot", 8));
    REQUIRE(!unlink("/mnt/work/image") && !close(image));
    Appender a{open("/mnt/work/append", O_CREAT | O_WRONLY | O_APPEND, 0600), 1};
    Appender b{open("/mnt/work/append", O_WRONLY | O_APPEND), 2};
    REQUIRE(a.fd >= 0 && b.fd >= 0);
    pthread_t first, second;
    REQUIRE(!pthread_create(&first, nullptr, append, &a) &&
            !pthread_create(&second, nullptr, append, &b));
    REQUIRE(!pthread_join(first, nullptr) && !pthread_join(second, nullptr) && !a.failed &&
            !b.failed);
    REQUIRE(!close(a.fd) && !close(b.fd));
    fd = open("/mnt/work/append", O_RDONLY);
    unsigned seen[2]{};
    uint32_t record[2];
    for (unsigned i = 0; i < 48; ++i) {
        REQUIRE(read(fd, record, sizeof(record)) == sizeof(record) && record[0] >= 1 &&
                record[0] <= 2);
        REQUIRE(record[1] == seen[record[0] - 1]++);
    }
    REQUIRE(read(fd, bytes, 1) == 0 && !close(fd));
    REQUIRE(seen[0] == 24 && seen[1] == 24);
    REQUIRE(!chmod("/mnt/work", 0755) && !mkdir("/mnt/work/inherit", 0755));
    REQUIRE(!chown("/mnt/work/inherit", 0, 3001) && !chmod("/mnt/work/inherit", 02755));
    auto defaults = acl_from_text("u::rwx,u:1001:rwx,g::r-x,m::rwx,o::---");
    REQUIRE(defaults && !acl_valid(defaults));
    REQUIRE(!acl_set_file("/mnt/work/inherit", ACL_TYPE_DEFAULT, defaults));
    umask(0777);
    fd = open("/mnt/work/inherit/file", O_CREAT | O_RDWR, 0666);
    REQUIRE(fd >= 0 && write(fd, "ACL", 3) == 3 && !fstat(fd, &status));
    REQUIRE((status.st_mode & 0777) == 0660 && status.st_gid == 3001);
    auto inherited = acl_get_fd(fd);
    REQUIRE(inherited && !acl_valid(inherited));
    auto* text = acl_to_text(inherited, nullptr);
    REQUIRE(text && strstr(text, "user:1001:rwx") && strstr(text, "mask::rw-"));
    acl_free(text);
    acl_free(inherited);
    REQUIRE(!fchmod(fd, 0640));
    REQUIRE(!mkdir("/mnt/work/inherit/sub", 0777));
    REQUIRE(!stat("/mnt/work/inherit/sub", &status) && (status.st_mode & 02777) == 02770);
    inherited = acl_get_file("/mnt/work/inherit/sub", ACL_TYPE_DEFAULT);
    REQUIRE(inherited && !acl_valid(inherited));
    acl_free(inherited);
    REQUIRE(!acl_delete_def_file("/mnt/work/inherit"));
    inherited = acl_get_file("/mnt/work/inherit", ACL_TYPE_DEFAULT);
    REQUIRE(inherited);
    acl_entry_t empty;
    REQUIRE(acl_get_entry(inherited, ACL_FIRST_ENTRY, &empty) == 0);
    acl_free(inherited);
    acl_free(defaults);
    umask(0);
    const int wide_fd = open("/mnt/work/acl-wide", O_RDWR | O_CREAT | O_EXCL, 0600);
    auto wide = acl_from_text("u::rw-,g::---,o::---");
    acl_entry_t owner;
    REQUIRE(wide_fd >= 0 && wide && acl_get_entry(wide, ACL_FIRST_ENTRY, &owner) == 1);
    for (uint32_t uid = 40000; uid < 40080; ++uid) {
        acl_entry_t entry;
        acl_permset_t permissions;
        REQUIRE(!acl_create_entry(&wide, &entry) && !acl_set_tag_type(entry, ACL_USER) &&
                !acl_set_qualifier(entry, &uid) && !acl_get_permset(entry, &permissions) &&
                !acl_add_perm(permissions, ACL_READ));
    }
    acl_tag_t tag;
    REQUIRE(!acl_calc_mask(&wide) && !acl_get_tag_type(owner, &tag) && tag == ACL_USER_OBJ);
    REQUIRE(!acl_set_fd(wide_fd, wide) && !acl_free(wide) && !fsync(wide_fd));
    tunix_acl legacy_acl{};
    REQUIRE(tunix_syscall6(TU_ACL_GET, wide_fd, 0, TU_ACL_ACCESS, uintptr_t(&legacy_acl),
                           sizeof(legacy_acl), 0) == -TU_ERANGE);
    REQUIRE(tunix_syscall6(TU_ACL_GET, wide_fd, 0, TU_ACL_ACCESS, 0, 0, TU_ACL_VECTOR) == 84);
    wide = acl_get_fd(wide_fd);
    text = acl_to_text(wide, nullptr);
    REQUIRE(wide && text && strstr(text, "user:40079:r--") && strstr(text, "mask::r--"));
    acl_free(text);
    acl_free(wide);
    REQUIRE(!fchmod(wide_fd, 0600));
    wide = acl_get_fd(wide_fd);
    text = acl_to_text(wide, nullptr);
    REQUIRE(wide && text && strstr(text, "user:40079:r--") && strstr(text, "mask::---"));
    acl_free(text);
    acl_free(wide);
    REQUIRE(!close(wide_fd) && !unlink("/mnt/work/acl-wide"));
    puts("ext2-write: 84-entry ACL vector, stable handles, legacy refusal and chmod passed");
    REQUIRE(!mkdir("/mnt/work/sticky", 01777));
    int protected_fd = open("/mnt/work/sticky/root", O_CREAT | O_RDWR, 0600);
    REQUIRE(protected_fd >= 0);
    auto child = fork();
    REQUIRE(child >= 0);
    if (!child) {
        REQUIRE(!setgroups(0, nullptr) && !setgid(1001) && !setuid(1001));
        const int readable = open("/mnt/work/inherit/file", O_RDONLY);
        REQUIRE(readable >= 0 && read(readable, bytes, 3) == 3 && !close(readable));
        REQUIRE(open("/mnt/work/inherit/file", O_WRONLY) == -1 && errno == EACCES);
        REQUIRE(chmod("/mnt/work/inherit/file", 0666) == -1 && errno == EPERM);
        REQUIRE(unlink("/mnt/work/sticky/root") == -1 && errno == EPERM);
        REQUIRE(setxattr("/mnt/work/sticky", "user.key", "v", 1, 0) == -1 && errno == EPERM);
        uint32_t flags = FS_NODUMP_FL;
        REQUIRE(ioctl(protected_fd, FS_IOC_SETFLAGS, &flags) == -1 && errno == EPERM);
        const int own = open("/mnt/work/sticky/owned", O_CREAT | O_EXCL | O_RDWR, 0600);
        REQUIRE(own >= 0 && !ioctl(own, FS_IOC_SETFLAGS, &flags));
        flags |= FS_JOURNAL_DATA_FL;
        REQUIRE(ioctl(own, FS_IOC_SETFLAGS, &flags) == -1 && errno == EPERM);
        REQUIRE(!ioctl(own, FS_IOC_GETFLAGS, &flags));
        REQUIRE((flags & (FS_JOURNAL_DATA_FL | FS_NODUMP_FL)) == FS_NODUMP_FL);
        REQUIRE(!close(own) && !unlink("/mnt/work/sticky/owned"));
        REQUIRE(fsetxattr(protected_fd, "user.key", "v", 1, 0) == -1 && errno == EACCES);
        REQUIRE(fgetxattr(protected_fd, "user.key", nullptr, 0) == -1 && errno == EACCES);
        REQUIRE(rename("/mnt/work/sticky/root", "/mnt/work/sticky/stolen") == -1 && errno == EPERM);
        REQUIRE(write(protected_fd, "fd", 2) ==
                2); // The inherited description retains its admitted access.
        _exit(0);
    }
    int status_code;
    REQUIRE(waitpid(child, &status_code, 0) == child && WIFEXITED(status_code) &&
            WEXITSTATUS(status_code) == 0);
    puts(
        "userspace: user.* binary xattrs, ACLs, descriptor rights, symlinks and orphan reads passed");
    REQUIRE(!close(fd) && !close(protected_fd));
    child = fork();
    REQUIRE(child >= 0);
    if (!child) {
        int descriptors[TU_OPEN_MAX], count = 0;
        while (count < TU_OPEN_MAX) {
            const int next = open("/dev/null", O_RDONLY);
            if (next < 0)
                break;
            descriptors[count++] = next;
        }
        REQUIRE(errno == EMFILE && count < TU_OPEN_MAX);
        REQUIRE(open("/mnt/work/no-fd", O_CREAT | O_WRONLY, 0600) == -1 && errno == EMFILE);
        REQUIRE(open("/mnt/work/inherit/file", O_WRONLY | O_TRUNC) == -1 && errno == EMFILE);
        for (int i = 0; i < count; ++i)
            close(descriptors[i]);
        _exit(0);
    }
    REQUIRE(waitpid(child, &status_code, 0) == child && WIFEXITED(status_code) &&
            WEXITSTATUS(status_code) == 0);
    REQUIRE(stat("/mnt/work/no-fd", &status) == -1 && errno == ENOENT);
    REQUIRE(!stat("/mnt/work/inherit/file", &status) && status.st_size == 3);
    child = fork();
    REQUIRE(child >= 0);
    if (!child) {
        const int directory = open("/mnt/work", O_RDONLY | O_DIRECTORY);
        REQUIRE(directory >= 0 &&
                !tunix_fd_rights_limit(directory, TU_RIGHT_LOOKUP | TU_RIGHT_CREATE));
        REQUIRE(!tunix_cap_enter());
        const int created = openat(directory, "confined", O_CREAT | O_WRONLY, 0600);
        REQUIRE(created >= 0 && write(created, "scoped", 6) == 6 && !close(created));
        REQUIRE(unlinkat(directory, "confined", 0) == -1 && errno == EPERM);
        REQUIRE(mkdirat(directory, "../escape", 0700) == -1 && errno == EPERM);
        REQUIRE(open("/mnt/work/confined", O_RDONLY) == -1 && errno == EPERM);
        _exit(0);
    }
    REQUIRE(waitpid(child, &status_code, 0) == child && WIFEXITED(status_code) &&
            WEXITSTATUS(status_code) == 0);
    for (unsigned tool = 0; tool < 2; ++tool) {
        child = fork();
        REQUIRE(child >= 0);
        if (!child) {
            const char* get[]{"getfacl", "/mnt/work/inherit/file", nullptr};
            const char* set[]{"setfacl", "--set", "u::rw-,u:1001:r--,g::---,m::r--,o::---",
                              "/mnt/work/inherit/file", nullptr};
            execve(tool ? "/mnt/setfacl" : "/mnt/getfacl",
                   const_cast<char* const*>(tool ? set : get), nullptr);
            _exit(91);
        }
        REQUIRE(waitpid(child, &status_code, 0) == child && WIFEXITED(status_code) &&
                WEXITSTATUS(status_code) == 0);
    }
    puts(
        "userspace: ext2 ACL inheritance, chmod masks, tools, sticky permissions and capability mutation passed");
    fd = open("/mnt/work/persist", O_CREAT | O_WRONLY, 0644);
    REQUIRE(fd >= 0 && write(fd, "persistent userspace bytes\n", 27) == 27 && !fdatasync(fd) &&
            !close(fd));
    file_allocation_tests();
    asynchronous_file_tests();
    file_future_locks();
    file_locked_relayout();
    timezone_file_tests();
    REQUIRE(namespace_race());
    file_mapping_tests();
    file_mapping_pressure_tests();
    metadata_cache_tests();
    for (unsigned variant = 0; variant < 3; ++variant) {
        child = fork();
        REQUIRE(child >= 0);
        if (!child) {
            const gid_t supplementary = 3001;
            REQUIRE(!setgroups(1, &supplementary) && !setgid(2001) && !setuid(1001));
            if (variant == 2) {
                REQUIRE(!prctl(PR_SET_NO_NEW_PRIVS, 1ul) && prctl(PR_GET_NO_NEW_PRIVS) == 1);
                REQUIRE(prctl(PR_SET_NO_NEW_PRIVS, 0ul) == -1 && errno == EINVAL);
                const auto inherited = fork();
                REQUIRE(inherited >= 0);
                if (inherited) {
                    int result;
                    REQUIRE(waitpid(inherited, &result, 0) == inherited && WIFEXITED(result));
                    _exit(WEXITSTATUS(result));
                }
                REQUIRE(prctl(PR_GET_NO_NEW_PRIVS) == 1);
            }
            const bool privileged = TUNIX_PRIV_EXEC_TEST && variant != 2;
            if (privileged) {
                close(0);
                close(1);
                close(2);
            }
            const char* mode = variant == 2 ? "nnp" : privileged ? "privileged" : "nosuid";
            const char* program =
                variant == 1 ? "/mnt/privileged-dynamic" : "/mnt/privileged-static";
            char* args[]{const_cast<char*>(program), const_cast<char*>(mode), nullptr};
            char* env[]{const_cast<char*>("SAFE=kept"), const_cast<char*>("LD_PRELOAD=/evil"),
                        const_cast<char*>("IFS=evil"), nullptr};
            execve(program, args, env);
            _exit(91);
        }
        REQUIRE(waitpid(child, &status_code, 0) == child);
        if (status_code)
            printf("privileged-test: variant=%u status=%d\n", variant, status_code);
        REQUIRE(WIFEXITED(status_code) && WEXITSTATUS(status_code) == 0);
    }
#if TUNIX_PRIV_EXEC_TEST
    auto await_mode = [&](const char* name, mode_t mode) {
        for (unsigned attempt = 0; attempt < 1000; ++attempt) {
            if (!chmod(name, mode))
                return;
            REQUIRE(errno == ETXTBSY);
            const timespec delay{0, 1000000};
            nanosleep(&delay, nullptr);
        }
        REQUIRE(false);
    };
    auto denied_exec = [&](const char* name, int expected) {
        auto pid = fork();
        REQUIRE(pid >= 0);
        if (!pid) {
            REQUIRE(!setgid(2001) && !setuid(1001));
            int preserved = open("/dev/null", O_RDONLY | O_CLOEXEC);
            REQUIRE(preserved >= 0);
            char* args[]{const_cast<char*>(name), nullptr};
            REQUIRE(execve(name, args, nullptr) == -1 && errno == expected);
            uid_t r, e, s;
            REQUIRE(!getresuid(&r, &e, &s) && r == 1001 && e == 1001 && s == 1001);
            REQUIRE(fcntl(preserved, F_GETFD) == FD_CLOEXEC);
            _exit(0);
        }
        int result;
        REQUIRE(waitpid(pid, &result, 0) == pid && !result);
    };
    await_mode("/mnt/ld-priv.so", 0777);
    denied_exec("/mnt/privileged-dynamic", EACCES);
    await_mode("/mnt/ld-priv.so", 0755);
    denied_exec("/mnt/privileged-link", EACCES);
    await_mode("/mnt/privileged-static", 06755);
    const int writer = open("/mnt/privileged-static", O_WRONLY);
    REQUIRE(writer >= 0);
    denied_exec("/mnt/privileged-static", ETXTBSY);
    REQUIRE(!close(writer));
    REQUIRE(!chown("/mnt/program", 0, 4001) && !chmod("/mnt/program", 06755));
    denied_exec("/mnt/program", ENOEXEC);
    puts("userspace: privileged exec rollback, writer exclusion and unsafe interpreters refused");
#endif
#if TUNIX_PRIV_EXEC_TEST
    puts(
        "userspace: privileged static/dynamic exec, saved IDs, secure environment and no_new_privs passed");
#else
    puts("userspace: nosuid static/dynamic exec and inherited no_new_privs passed");
#endif
    // Allocate only a sparse inode here. After syncing its name the guest
    // will modify a hole with MS_SYNC as its sole persistence boundary.
    int sparse_fd = -1;
    if (!strcmp(version.f_fstypename, "ext4")) {
        // Overwrite an already-enrolled data-journal page, first through
        // the file descriptor and then through a shared write-fault window.
        // Keep the file on disk for an independent post-crash check.
        const int fd = open("/mnt/work/changed", O_CREAT | O_EXCL | O_RDWR, 0600);
        constexpr size_t span = 16 * 4096;
        auto* payload = static_cast<char*>(malloc(span));
        REQUIRE(fd >= 0 && payload);
        memset(payload, 'a', span);
        REQUIRE(write(fd, payload, span) == long(span));
        memset(payload, 'b', span);
        REQUIRE(pwrite(fd, payload + 13, span - 13, 7) == long(span - 13));
        free(payload);
        auto* view =
            static_cast<char*>(mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        REQUIRE(view != MAP_FAILED);
        for (unsigned i = 0; i < span; i += 4096) {
            REQUIRE(view[i + 35] == 'b');
            view[i + 35] = 'c';
        }
        // A second mapping starts one page into the file. Replace an
        // interior page, then each boundary. Sync must still revoke all
        // remaining writable aliases before the next generation of stores.
        auto* alias = static_cast<char*>(
            mmap(nullptr, span - 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 4096));
        REQUIRE(alias != MAP_FAILED);
        for (unsigned i = 1; i < 16; ++i)
            alias[(i - 1) * 4096 + 43] = 'e';
        REQUIRE(pwrite(fd, "fg", 2, 8 * 4096 - 1) == 2);
        REQUIRE(pwrite(fd, "d", 1, 4095) == 1);
        REQUIRE(pwrite(fd, "h", 1, span - 1) == 1);
        REQUIRE(view[4095] == 'd' && alias[7 * 4096 - 1] == 'f' && alias[7 * 4096] == 'g' &&
                alias[span - 4097] == 'h' && !fsync(fd));
        for (unsigned i = 0; i < 16; ++i) {
            view[i * 4096 + 36] = 'i';
            if (i)
                alias[(i - 1) * 4096 + 44] = 'j';
        }
        REQUIRE(!msync(view, span, MS_SYNC));
        REQUIRE(!munmap(alias, span - 4096) && !munmap(view, span) && !close(fd));
        sparse_fd = open("/mnt/work/mapped-sync", O_CREAT | O_EXCL | O_RDWR, 0600);
        REQUIRE(sparse_fd >= 0 && !ftruncate(sparse_fd, 12288) && !fsync(sparse_fd));
    }
    // Persist the fixture's namespace explicitly before the host stops the VM.
    // File synchronization above covers payloads; directory sync includes names.
    int directory = open("/mnt/work", O_RDONLY | O_DIRECTORY);
    REQUIRE(directory >= 0 && !fsync(directory) && !close(directory));
    directory = open("/mnt", O_RDONLY | O_DIRECTORY);
    REQUIRE(directory >= 0 && !fsync(directory) && !close(directory));
    if (sparse_fd >= 0) {
        auto* bytes = static_cast<char*>(
            mmap(nullptr, 12288, PROT_READ | PROT_WRITE, MAP_SHARED, sparse_fd, 0));
        REQUIRE(bytes != MAP_FAILED && !close(sparse_fd) && !bytes[4103]);
        bytes[4103] = 'M';
        REQUIRE(!msync(bytes + 4096, 4096, MS_SYNC));
        // Deliberately leave this mapping live across the power cut.
    }
    umask(previous);
    puts(
        "userspace: writable ext2 namespace, metadata, sparse I/O, append and image leases passed");
}
#endif

#if TUNIX_FAT32_WRITE_TEST
namespace {
void fat_check(bool ok, unsigned line) {
    if (!ok) {
        printf("fat32-write: failed line=%u errno=%d\n", line, errno);
        _exit(91);
    }
}

#define FAT_CHECK(x) fat_check(bool(x), __LINE__)

[[gnu::noinline, gnu::aligned(4096)]] void fat_locked_relayout() {
    constexpr size_t page = 4096, total = 16 * page, boundary = total - page;
    const char* path = "/mnt/work/locked-tail";
    const int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    FAT_CHECK(fd >= 0 && !ftruncate(fd, boundary + 512));
    FAT_CHECK(pwrite(fd, "P", 1, boundary + 17) == 1);
    auto* mapping = static_cast<char*>(mmap(nullptr, total, PROT_READ, MAP_SHARED, fd, 0));
    FAT_CHECK(mapping != MAP_FAILED && !mlock(mapping, total));
    (void)resident_file_test_bytes();
    const auto resident = resident_file_test_bytes();

    // The fixture uses 512-byte clusters. Growth adds sectors to the alias,
    // shrink releases them, and an extending write claims them again.
    FAT_CHECK(!ftruncate(fd, boundary + 3500));
    FAT_CHECK(resident_file_test_bytes() == resident);
    FAT_CHECK(mapping[boundary + 17] == 'P' && mapping[boundary + 2400] == 0);
    FAT_CHECK(pwrite(fd, "X", 1, boundary + 2400) == 1);
    FAT_CHECK(!ftruncate(fd, boundary + 1024));
    FAT_CHECK(resident_file_test_bytes() == resident);
    FAT_CHECK(mapping[boundary + 17] == 'P' && mapping[boundary + 2400] == 0);
    FAT_CHECK(pwrite(fd, "Q", 1, boundary + 2700) == 1);
    FAT_CHECK(resident_file_test_bytes() == resident);
    FAT_CHECK(mapping[boundary + 17] == 'P' && mapping[boundary + 2400] == 0 &&
              mapping[boundary + 2700] == 'Q');
    const auto before_growth = resident_file_test_bytes();
    FAT_CHECK(!ftruncate(fd, total + 5 * page));
    FAT_CHECK(resident_file_test_bytes() == before_growth);
    FAT_CHECK(!ftruncate(fd, boundary + 2701));
    FAT_CHECK(resident_file_test_bytes() == before_growth);
    FAT_CHECK(!fsync(fd) && !munlock(mapping, total) && !munmap(mapping, total) && !close(fd));
    puts("userspace: FAT32 locked aliases survive truncate and extending writes passed");
}
}

extern "C" void fat32_write_tests() {
    FAT_CHECK(!mkdir("/mnt/work", 0755));
    lockf_test();
    flock_test();
    file_size_limit_test(false);
    int fd = open("/mnt/work/Unicode ☃ file.txt", O_CREAT | O_EXCL | O_RDWR, 0600);
    FAT_CHECK(fd >= 0);
    constexpr char data[] = "persistent FAT32 bytes\n";
    FAT_CHECK(pwrite(fd, data, sizeof(data) - 1, 4097) == sizeof(data) - 1);
    char bytes[64];
    FAT_CHECK(pread(fd, bytes, sizeof(bytes), 0) == sizeof(bytes));
    for (auto c : bytes)
        FAT_CHECK(!c);
    FAT_CHECK(!ftruncate(fd, 0));
    FAT_CHECK(write(fd, data, sizeof(data) - 1) == sizeof(data) - 1);
    struct stat before, after;
    FAT_CHECK(!fstat(fd, &before));
    FAT_CHECK(!rename("/mnt/work/Unicode ☃ file.txt", "/mnt/work/persist.txt"));
    FAT_CHECK(!stat("/mnt/work/PERSIST.TXT", &after) && before.st_ino == after.st_ino);
    FAT_CHECK(!fsync(fd) && !close(fd));
    fd = open("/mnt/work/unlinked", O_CREAT | O_RDWR, 0666);
    FAT_CHECK(fd >= 0 && write(fd, data, sizeof(data) - 1) == sizeof(data) - 1);
    FAT_CHECK(!fstat(fd, &before) && !unlink("/mnt/work/unlinked"));
    int next = open("/mnt/work/reused", O_CREAT | O_RDWR, 0666);
    FAT_CHECK(next >= 0 && !fstat(next, &after) && after.st_ino != before.st_ino);
    FAT_CHECK(pread(fd, bytes, sizeof(data) - 1, 0) == sizeof(data) - 1);
    FAT_CHECK(!memcmp(bytes, data, sizeof(data) - 1));
    FAT_CHECK(!close(fd) && !close(next) && !unlink("/mnt/work/reused"));
    FAT_CHECK(!mkdir("/mnt/work/dir", 0755) && !chdir("/mnt/work/dir"));
    FAT_CHECK(!rename("/mnt/work", "/mnt/moved"));
    char cwd[64];
    FAT_CHECK(getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, "/mnt/moved/dir"));
    FAT_CHECK(!chdir("/") && !rmdir("/mnt/moved/dir"));
    FAT_CHECK(!rename("/mnt/moved", "/mnt/work"));
    fd = open("/mnt/work/async.txt", O_CREAT | O_EXCL | O_RDWR | O_APPEND, 0600);
    FAT_CHECK(fd >= 0);
    char message[] = "async";
    aiocb append{}, fence{};
    append.aio_fildes = fence.aio_fildes = fd;
    append.aio_buf = message;
    append.aio_nbytes = sizeof(message);
    append.aio_offset = -1;
    append.aio_sigevent.sigev_notify = fence.aio_sigevent.sigev_notify = SIGEV_NONE;
    const aiocb* list[]{&fence};
    const timespec deadline{5, 0};
    FAT_CHECK(!aio_write(&append) && !aio_fsync(O_SYNC, &fence) &&
              !aio_suspend(list, 1, &deadline));
    FAT_CHECK(aio_return(&fence) == 0 && aio_return(&append) == sizeof(message));
    FAT_CHECK(!lseek(fd, 0, SEEK_CUR) && read(fd, bytes, sizeof(message)) == sizeof(message));
    FAT_CHECK(!memcmp(bytes, message, sizeof(message)) && !close(fd) &&
              !unlink("/mnt/work/async.txt"));
    puts("userspace: FAT32 asynchronous append and sync passed");
    FAT_CHECK(link("/mnt/work/persist.txt", "/mnt/alias") == -1 && errno == ENOTSUP);
    FAT_CHECK(symlink("persist.txt", "/mnt/sym") == -1 && errno == ENOTSUP);
    FAT_CHECK(chmod("/mnt/work/persist.txt", 0600) == -1 && errno == ENOTSUP);
    int directory = open("/mnt/work", O_RDONLY | O_DIRECTORY);
    FAT_CHECK(directory >= 0 && !fsync(directory) && !close(directory));
    FAT_CHECK(namespace_race());
    file_mapping_tests();
    file_mapping_pressure_tests();
    fat_locked_relayout();
    metadata_cache_tests();
    printf("userspace: writable FAT32 names, identity, lifetime and persistence passed\n");
}
#endif

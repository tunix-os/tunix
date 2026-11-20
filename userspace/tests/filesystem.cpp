#include <tunix.h>
#include <tunix/sysctl.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <glob.h>
#include <dirent.h>
#include <sys/uio.h>
#include <time.h>
#include <pthread.h>
#include <sys/acl.h>
#include <sys/prctl.h>
#include <tunix/capability.h>

#if TUNIX_EXT2_WRITE_TEST || TUNIX_FAT32_WRITE_TEST
namespace {
void mapping_check(bool ok, unsigned line) {
    if (!ok) {
        printf("file-mmap: failed line=%u errno=%d\n", line, errno);
        _exit(91);
    }
}

#define MAP_CHECK(x) mapping_check(bool(x), __LINE__)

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
    MAP_CHECK(pread(fd, output, 4096, 0) == 4096);
    for (unsigned i = 0; i < 4096; ++i)
        MAP_CHECK(output[i] == 0x5a);
    MAP_CHECK(!fsync(fd) && !close(fd) && !unlink("/mnt/write-prefix"));
    MAP_CHECK(!munmap(input, 2 * half));
    free(output);
    puts("userspace: full overwrite, failed-copy preservation and short-write prefix passed");
}

void file_mapping_tests() {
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
            for (unsigned i = 0; i < sizeof(block); ++i) block[i] = uint8_t(3 * i + pass);
            REQUIRE(write(fd, block, sizeof(block)) == ssize_t(sizeof(block)));
        }
        REQUIRE(!fsync(fd));
        for (unsigned pass = 0; pass < 7; ++pass) {
            REQUIRE(pread(fd, block, sizeof(block), pass * sizeof(block)) == ssize_t(sizeof(block)));
            for (unsigned i = 0; i < sizeof(block); ++i) REQUIRE(block[i] == uint8_t(3 * i + pass));
        }
        REQUIRE(!close(fd) && !unlink("/mnt/append-tail-test"));
    }

    timespec now;
    REQUIRE(!clock_gettime(CLOCK_REALTIME, &now) && now.tv_sec > 1700000000);
    REQUIRE(time(nullptr) >= now.tv_sec);
    const mode_t previous = umask(0027);
    REQUIRE(!mkdir("/mnt/work", 0777));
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
    REQUIRE(!link("/mnt/work/file", "/mnt/work/hard") && !fstat(fd, &status) &&
            status.st_nlink == 2);
    REQUIRE(!unlink("/mnt/work/file") && !unlink("/mnt/work/hard"));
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
    REQUIRE(!symlink("/mnt/work", "/mnt/work/absolute"));
    REQUIRE(realpath("/mnt/work/absolute/../work/dangling", canonical) &&
            !strcmp(canonical, "/mnt/work/created"));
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
        REQUIRE(rename("/mnt/work/sticky/root", "/mnt/work/sticky/stolen") == -1 && errno == EPERM);
        REQUIRE(write(protected_fd, "fd", 2) ==
                2); // The inherited description retains its admitted access.
        _exit(0);
    }
    int status_code;
    REQUIRE(waitpid(child, &status_code, 0) == child && WIFEXITED(status_code) &&
            WEXITSTATUS(status_code) == 0);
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
    // Persist the fixture's namespace explicitly before the host stops the VM.
    // File synchronization above covers payloads; directory sync includes names.
    int directory = open("/mnt/work", O_RDONLY | O_DIRECTORY);
    REQUIRE(directory >= 0 && !fsync(directory) && !close(directory));
    directory = open("/mnt", O_RDONLY | O_DIRECTORY);
    REQUIRE(directory >= 0 && !fsync(directory) && !close(directory));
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
}

extern "C" void fat32_write_tests() {
    FAT_CHECK(!mkdir("/mnt/work", 0755));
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
    FAT_CHECK(link("/mnt/work/persist.txt", "/mnt/alias") == -1 && errno == ENOTSUP);
    FAT_CHECK(symlink("persist.txt", "/mnt/sym") == -1 && errno == ENOTSUP);
    FAT_CHECK(chmod("/mnt/work/persist.txt", 0600) == -1 && errno == ENOTSUP);
    int directory = open("/mnt/work", O_RDONLY | O_DIRECTORY);
    FAT_CHECK(directory >= 0 && !fsync(directory) && !close(directory));
    FAT_CHECK(namespace_race());
    file_mapping_tests();
    file_mapping_pressure_tests();
    metadata_cache_tests();
    printf("userspace: writable FAT32 names, identity, lifetime and persistence passed\n");
}
#endif

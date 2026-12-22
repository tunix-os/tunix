// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Storage benchmark for Tunix and comparison guests. Uses exclusive creation and validates every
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
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifndef FSBENCH_STANDALONE
#include <tunix/sysctl.h>
#include <tunix.h>
#include <tunix/ipc.h>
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

// Tag every 512 bytes with its absolute position. A repeated payload alone
// cannot detect misdirected sectors, sub-page swaps or a 32-bit offset wrap.
// Keep fixed trip counts for vectorization on both Tunix and the peer guests.
constexpr unsigned unit = 4096;
constexpr unsigned record = 512;
constexpr unsigned payload = record - sizeof(uint64_t);

uint64_t tag(uint64_t offset, uint8_t mask) {
    return offset ^ (0x0101010101010101ULL * mask);
}

uint8_t seed(uint64_t offset, uint8_t mask) {
    return uint8_t((offset >> 8) ^ (offset >> 20) ^ mask);
}

void fill(uint8_t* data, uint64_t offset, unsigned bytes, uint8_t mask) {
    for (unsigned pos = 0; pos < bytes; pos += record, data += record, offset += record) {
        const auto key = seed(offset, mask);
        for (unsigned i = 0; i < payload; ++i)
            data[i] = uint8_t(i ^ (i >> 8) ^ key);
        const auto stamp = tag(offset, mask);
        memcpy(data + payload, &stamp, sizeof(stamp));
    }
}

bool verify_pages(const uint8_t* data, uint64_t offset, unsigned pages, uint8_t mask) {
    for (unsigned page = 0; page < pages; ++page) {
        for (unsigned pos = 0; pos < unit; pos += record, data += record, offset += record) {
            const auto key = seed(offset, mask);
            uint8_t difference = 0;
            for (unsigned i = 0; i < payload; ++i)
                difference |= data[i] ^ uint8_t(i ^ (i >> 8) ^ key);
            uint64_t stamp;
            memcpy(&stamp, data + payload, sizeof(stamp));
            if (difference || stamp != tag(offset, mask)) {
                fprintf(stderr,
                        "fsbench: sector offset=%llu expected_tag=%llx actual_tag=%llx "
                        "payload_mismatch=%u\n",
                        (unsigned long long)offset, (unsigned long long)tag(offset, mask),
                        (unsigned long long)stamp, unsigned(difference != 0));
                return false;
            }
        }
    }
    return true;
}

void transform_pages(uint8_t* data, unsigned pages) {
    for (unsigned page = 0; page < pages; ++page, data += unit)
        for (unsigned i = 0; i < unit; ++i)
            data[i] ^= 0x5a;
}

struct Durability {
    unsigned records;
    uint64_t elapsed, median, p95, p99;
};

// One full application transaction per append. Include the write and data
// fence in every percentile. Exclude sorting and serial output from the timer.
bool append_records(int fd, uint8_t* buffer, uint64_t base, unsigned count, Durability& report) {
    auto* latency = static_cast<uint64_t*>(malloc(size_t(count) * sizeof(uint64_t)));
    if (!latency)
        return false;
    const auto start = now();
    for (unsigned i = 0; i < count; ++i) {
        const auto offset = base + uint64_t(i) * unit;
        fill(buffer, offset, unit, 0);
        const auto before = now();
        if (pwrite(fd, buffer, unit, offset) != unit || fdatasync(fd)) {
            free(latency);
            return false;
        }
        latency[i] = now() - before;
    }
    const auto elapsed = now() - start;
    qsort(latency, count, sizeof(uint64_t), [](const void* a, const void* b) {
        const auto x = *static_cast<const uint64_t*>(a), y = *static_cast<const uint64_t*>(b);
        return (x > y) - (x < y);
    });
    report = {count, elapsed, latency[count / 2], latency[size_t(count) * 95 / 100],
              latency[size_t(count) * 99 / 100]};
    free(latency);
    return true;
}

void report_records(const Durability& r) {
    printf("fsbench_sync4k count=%u append_ns=%llu p50_ns=%llu p95_ns=%llu p99_ns=%llu\n",
           r.records, (unsigned long long)r.elapsed, (unsigned long long)r.median,
           (unsigned long long)r.p95, (unsigned long long)r.p99);
}

// One process updates disjoint halves of the same file through two interfaces.
// A small pwrite should not have to protect every existing writable PTE in
// the other half. Keep the whole mapping resident when memory permits, and
// check both the data visible to the mapping and the bytes recovered later.
bool mixed_aliases(int fd, uint8_t* buffer, uint64_t bytes) {
    const unsigned pages = bytes / unit;
    auto* view =
        static_cast<uint8_t*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    if (view == MAP_FAILED)
        return false;
    bool ok = verify_pages(view, 0, pages, 0);
    uint64_t edits = 0, sync = 0;
    for (unsigned round = 0; round < 2; ++round) {
        const uint8_t mask = round ? 0 : 0x5a;
        const auto start = now();
        for (unsigned i = 0; ok && i < pages / 2; ++i) {
            const auto offset = uint64_t(i + pages / 2) * unit;
            transform_pages(view + uint64_t(i) * unit, 1);
            fill(buffer, offset, unit, mask);
            ok = pwrite(fd, buffer, unit, offset) == unit;
        }
        const auto written = now();
        ok = ok && !msync(view, bytes, MS_SYNC);
        edits += written - start;
        sync += now() - written;
        ok = ok && verify_pages(view, 0, pages, mask);
    }
    if (munmap(view, bytes) || !ok)
        return false;
    printf("fsbench_aliases pairs=%u edits_ns=%llu sync_ns=%llu\n", pages,
           (unsigned long long)edits, (unsigned long long)sync);
    return true;
}

// Deterministic permutation: one request to every 4 KiB page, with no
// replacement. The comparison guests execute this same source and sequence.
bool mixed_io(int fd, uint8_t* buffer, uint64_t bytes) {
    const unsigned pages = bytes / unit;
    const unsigned syncs = pages / 4;

    struct Scratch {
        unsigned* order;

        ~Scratch() {
            free(order);
        }
    } work{static_cast<unsigned*>(malloc(pages * sizeof(unsigned)))};

    if (!work.order)
        return false;
    uint32_t random = 0xc18a112d;
    for (unsigned i = 0; i < pages; ++i) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        work.order[i] = i;
        const auto j = random % (i + 1);
        work.order[i] = work.order[j];
        work.order[j] = i;
    }
    profile_bank(2);
    auto start = now();
    for (unsigned i = 0; i < pages; ++i) {
        const auto offset = uint64_t(work.order[i]) * unit;
        fill(buffer, offset, unit, 0x5a);
        if (pwrite(fd, buffer, unit, offset) != unit)
            return false;
    }
    if (fdatasync(fd))
        return false;
    const auto written = now() - start;
    profile_bank(3);
    start = now();
    for (unsigned i = pages; i--;) {
        const auto offset = uint64_t(work.order[i]) * unit;
        const auto result = pread(fd, buffer, unit, offset);
        if (result != unit) {
            fprintf(stderr, "fsbench: pread offset=%llu result=%ld errno=%d\n",
                    (unsigned long long)offset, long(result), result < 0 ? errno : 0);
            return false;
        }
        if (!verify_pages(buffer, offset, 1, 0x5a))
            return false;
    }
    const auto read = now() - start;
    // A separate VMA makes the read-fault cost visible independently of
    // first-write faults. Both phases begin without any user translations.
    profile_bank(8);
    start = now();
    auto* view = static_cast<uint8_t*>(mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0));
    if (view == MAP_FAILED || !verify_pages(view, 0, pages, 0x5a) || munmap(view, bytes))
        return false;
    const auto mapped_read = now() - start;
    profile_bank(4);
    start = now();
    auto* mapping =
        static_cast<uint8_t*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    if (mapping == MAP_FAILED)
        return false;
    const auto ready = now();
    transform_pages(mapping, pages);
    const auto dirty = now();
    const auto synced = msync(mapping, bytes, MS_SYNC);
    const auto flushed = now();
    if (munmap(mapping, bytes) || synced)
        return false;
    const auto mapped = now() - start;
    printf("fsbench_mmap pages=%u read_verify_ns=%llu setup_ns=%llu dirty_ns=%llu "
           "sync_ns=%llu unmap_ns=%llu\n",
           pages, (unsigned long long)mapped_read, (unsigned long long)(ready - start),
           (unsigned long long)(dirty - ready), (unsigned long long)(flushed - dirty),
           (unsigned long long)(mapped - (flushed - start)));
    printf("fsbench_random pages=%u write_sync_ns=%llu read_verify_ns=%llu mapped_sync_ns=%llu\n",
           pages, (unsigned long long)written, (unsigned long long)read,
           (unsigned long long)mapped);

    profile_bank(5);
    Durability report;
    if (!append_records(fd, buffer, bytes, syncs, report))
        return false;
    profile_bank(1);
    report_records(report);

    // A previous sync already made all generations durable. Measure followers
    // separately so they cannot dilute the dirty-record distribution.
    start = now();
    for (unsigned i = 0; i < syncs; ++i)
        if (fsync(fd))
            return false;
    const auto full = now();
    for (unsigned i = 0; i < syncs; ++i)
        if (fdatasync(fd))
            return false;
    printf("fsbench_clean count=%u fsync_ns=%llu fdatasync_ns=%llu\n", syncs,
           (unsigned long long)(full - start), (unsigned long long)(now() - full));
    for (uint64_t offset = 0; offset < bytes + syncs * uint64_t(unit); offset += unit) {
        const auto result = pread(fd, buffer, unit, offset);
        if (result != unit) {
            fprintf(stderr, "fsbench: pread offset=%llu result=%ld errno=%d\n",
                    (unsigned long long)offset, long(result), result < 0 ? errno : 0);
            return false;
        }
        if (!verify_pages(buffer, offset, 1, 0))
            return false;
    }
    return true;
}

bool mixed_metadata(const char* path, unsigned files) {
    // Never open or replace a pre-existing namespace. An interrupted run
    // leaves its private directory for inspection.
    auto length = strlen(path) + sizeof(".tree");
    auto* tree = static_cast<char*>(malloc(length));
    if (!tree)
        return false;
    snprintf(tree, length, "%s.tree", path);
    const int dir = mkdir(tree, 0700) ? -1 : open(tree, O_DIRECTORY | O_RDONLY | O_NOFOLLOW);
    auto failed = [](const char* operation, const char* name) {
        const int error = errno;
        fprintf(stderr, "fsbench: %s %s errno=%d\n", operation, name, error);
        return false;
    };
    if (dir < 0) {
        failed("create or open", tree);
        free(tree);
        return false;
    }
    auto run = [&] {
        profile_bank(6);
        const auto begin = now();
        char old[40], renamed[40];
        for (unsigned i = 0; i < files; ++i) {
            snprintf(old, sizeof(old), "item-%08u", i);
            const int item = openat(dir, old, O_CREAT | O_EXCL | O_RDWR, 0600);
            if (item < 0 || close(item))
                return failed(item < 0 ? "openat" : "close", old);
        }
        if (fsync(dir))
            return failed("fsync", tree);
        const auto created = now();
        for (unsigned i = files; i--;) {
            snprintf(old, sizeof(old), "item-%08u", i);
            snprintf(renamed, sizeof(renamed), "renamed-%08u", i);
            struct stat info{};
            if (renameat(dir, old, dir, renamed))
                return failed("renameat", old);
            if (fstatat(dir, renamed, &info, 0))
                return failed("fstatat", renamed);
            if (!S_ISREG(info.st_mode) || info.st_size) {
                fprintf(stderr, "fsbench: expected empty regular file at %s\n", renamed);
                return false;
            }
        }
        if (fsync(dir))
            return failed("fsync", tree);
        const auto moved = now();
        profile_bank(7);
        const auto removing = now();
        for (unsigned i = 0; i < files; ++i) {
            snprintf(renamed, sizeof(renamed), "renamed-%08u", i);
            if (unlinkat(dir, renamed, 0))
                return failed("unlinkat", renamed);
        }
        if (fsync(dir))
            return failed("fsync", tree);
        printf("fsbench_metadata files=%u create_ns=%llu rename_stat_ns=%llu unlink_ns=%llu\n",
               files, (unsigned long long)(created - begin), (unsigned long long)(moved - created),
               (unsigned long long)(now() - removing));
        return true;
    };
    bool okay = run();
    profile_bank(1);
    if (close(dir))
        okay = failed("close", tree);
    if (okay && rmdir(tree))
        okay = failed("rmdir", tree);
    free(tree);
    return okay;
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

// Each child writes its own shared record, observed only after waitpid. Serial
// consoles and display compositors must not serialize the workload being timed.
struct StreamReport {
    uint64_t released, opened, finished;
    uint64_t write, sync, cpu;
    Durability durable;

    struct Pass {
        uint64_t elapsed, cpu;
    } passes[2];
};

void report_write(uint64_t bytes, const StreamReport& report) {
    printf("fsbench bytes=%llu write_ns=%llu fsync_ns=%llu durable_ns=%llu cpu_ns=%llu\n",
           (unsigned long long)bytes, (unsigned long long)report.write,
           (unsigned long long)report.sync, (unsigned long long)(report.write + report.sync),
           (unsigned long long)report.cpu);
}

void report_pass(uint64_t bytes, unsigned pass, const StreamReport& report) {
    const auto& sample = report.passes[pass - 1];
    printf("fsbench pass=%u bytes=%llu read_verify_ns=%llu cpu_ns=%llu\n", pass,
           (unsigned long long)bytes, (unsigned long long)sample.elapsed,
           (unsigned long long)sample.cpu);
}

StreamReport* allocate_reports(size_t bytes) {
#ifdef FSBENCH_STANDALONE
    return static_cast<StreamReport*>(
        mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
#else
    // An unnamed Tunix shared object can be closed immediately after mapping.
    const int object = tunix_shm_create(bytes, O_CLOEXEC);
    if (object < 0)
        return static_cast<StreamReport*>(MAP_FAILED);
    auto* reports = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0);
    close(object);
    return static_cast<StreamReport*>(reports);
#endif
}

int workload(int argc, char** argv, StreamReport* deferred);

// A sequential stream is bounded by signed file offsets. The mixed
// permutation and per-record reports address 4 KiB records with uint32_t.
constexpr uint64_t max_mib = INT64_MAX >> 20;
constexpr uint64_t indexed_mib = UINT32_MAX / ((1u << 20) / unit);

bool dimension(const char* text, unsigned long& value) {
    if (*text < '0' || *text > '9')
        return false;
    char* end;
    errno = 0;
    value = strtoul(text, &end, 10);
    return !errno && !*end && value != 0;
}

// A shared start gate excludes fork/setup from the measured workload. Each child
// owns a distinct exclusive-create file; this measures the complete mixed
// create/fsync/two-verify/parent-sync workload, not pure write bandwidth.
int parallel_benchmark(char** argv, unsigned long mib) {
    unsigned long streams_value;
    if (!dimension(argv[4], streams_value) || streams_value > INT32_MAX ||
        streams_value > (UINT64_MAX >> 20) / mib)
        return 2;
    struct rlimit limit;
    if (getrlimit(RLIMIT_NPROC, &limit) || streams_value >= limit.rlim_cur) {
        fputs("fsbench: unable to admit workers within the process limit\n", stderr);
        return 2;
    }
    const unsigned streams = unsigned(streams_value);
    // The actual fork can still fail, for example if other processes
    // belonging to this UID already consume part of the allowance.
    const size_t page = getpagesize();
    const auto bytes = (streams * sizeof(StreamReport) + page - 1) / page * page;

    struct Workers {
        pid_t* children;
        uint8_t* tokens;
        StreamReport* reports;
        size_t bytes;

        ~Workers() {
            if (reports != MAP_FAILED)
                munmap(reports, bytes);
            free(children);
            free(tokens);
        }
    } workers{static_cast<pid_t*>(calloc(streams, sizeof(pid_t))),
              static_cast<uint8_t*>(malloc(streams)), allocate_reports(bytes), bytes};

    if (!workers.children || !workers.tokens || workers.reports == MAP_FAILED)
        return 1;
    int ready[2], gate[2];
    if (pipe(ready))
        return 1;
    if (pipe(gate)) {
        close(ready[0]);
        close(ready[1]);
        return 1;
    }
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
            auto& report = workers.reports[started];
            if (!strcmp(argv[3], "parallel-sync"))
                report.durable.records = (mib << 20) / unit;
            report.released = now();
            const int result = okay ? workload(3, arguments, &report) : 1;
            report.finished = now();
            _exit(result);
        }
        workers.children[started] = child;
    }
    close(ready[1]);
    close(gate[0]);
    auto* tokens = workers.tokens;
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
            result = waitpid(workers.children[i], &status, 0);
        } while (result < 0 && errno == EINTR);
        okay &= result == workers.children[i] && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    if (!okay) {
        fputs("fsbench: parallel workload failed\n", stderr);
        return 1;
    }
    const auto elapsed = now() - start;
    for (unsigned i = 0; i < streams; ++i) {
        const auto& report = workers.reports[i];
        // Include scheduler dispatch, opening the file and final cleanup in
        // the end-to-end wall clock. Report checkpoints relative to the gate.
        printf("fsbench_stream index=%u released_ns=%llu opened_ns=%llu finished_ns=%llu\n", i,
               (unsigned long long)(report.released - start),
               (unsigned long long)(report.opened - start),
               (unsigned long long)(report.finished - start));
        if (report.durable.records)
            report_records(report.durable);
        else
            report_write(mib << 20, report);
        for (unsigned pass = 1; pass <= 2; ++pass)
            report_pass(mib << 20, pass, report);
        puts("fsbench: verified");
    }
    printf("fsbench_parallel streams=%u per_stream_mib=%s mixed_ns=%llu\n", streams, argv[2],
           (unsigned long long)elapsed);
    puts("fsbench_parallel: verified");
    return 0;
}

int workload(int argc, char** argv, StreamReport* deferred) {
    StreamReport local{};
    auto& report = deferred ? *deferred : local;
    const bool parallel =
        argc == 5 && (!strcmp(argv[3], "parallel") || !strcmp(argv[3], "parallel-sync"));
    if (!parallel && argc != 3 &&
        !(argc == 4 && (!strcmp(argv[3], "overwrite") || !strcmp(argv[3], "remove") ||
                        !strcmp(argv[3], "orphan") || !strcmp(argv[3], "truncate") ||
                        !strcmp(argv[3], "crash") || !strcmp(argv[3], "read") ||
                        !strcmp(argv[3], "profile") || !strcmp(argv[3], "mixed")))) {
        fputs(
            "usage: fsbench NEW_FILE MiB [overwrite|remove|orphan|truncate|read|profile|crash|mixed|parallel N|parallel-sync N]\n",
            stderr);
        return 2;
    }
    unsigned long mib;
    if (!dimension(argv[2], mib) || mib > max_mib ||
        (argc >= 4 && (!strcmp(argv[3], "mixed") || !strcmp(argv[3], "parallel-sync")) &&
         mib > indexed_mib))
        return 2;
    if (parallel)
        return parallel_benchmark(argv, mib);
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
    if (deferred)
        report.opened = now();
    // Deliberately omit all sync/close operations. The VM fixture stops us at
    // the marker and inspects recovery independently; never use on valuable data.
    if (argc == 4 && !strcmp(argv[3], "crash")) {
        for (uint64_t offset = 0; offset < bytes; offset += chunk) {
            fill(buffer, offset, chunk, 0);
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
        if (report.durable.records) {
            okay = append_records(fd, buffer, 0, report.durable.records, report.durable);
        } else if (!reading) {
            if (profiling)
                profile_bank(phase ? 5 : 2);
            Usage usage;
            const auto cpu_start = now(CLOCK_PROCESS_CPUTIME_ID);
            const auto start = now();
            for (uint64_t offset = 0; offset < bytes && okay; offset += chunk) {
                fill(buffer, offset, chunk, phase ? 0x5a : 0);
                okay = transfer(fd, buffer, chunk, true);
            }
            const auto written = now();
            if (okay && fsync(fd)) {
                perror("fsbench: fsync");
                okay = false;
            }
            const auto durable = now();
            const auto cpu_durable = now(CLOCK_PROCESS_CPUTIME_ID) - cpu_start;
            report.write = written - start;
            report.sync = durable - written;
            report.cpu = cpu_durable;
            if (okay && !deferred)
                report_write(bytes, report);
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
                if (okay && pass <= 2)
                    okay = verify_pages(buffer, offset, chunk / unit, phase ? 0x5a : 0);
            }
            const auto elapsed = now() - before;
            const auto cpu = now(CLOCK_PROCESS_CPUTIME_ID) - cpu_before;
            if (okay && pass <= 2) {
                report.passes[pass - 1] = {elapsed, cpu};
                if (!deferred)
                    report_pass(bytes, pass, report);
            }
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
    if (okay && argc == 4 && !strcmp(argv[3], "mixed"))
        okay = mixed_io(fd, buffer, bytes) && mixed_metadata(argv[1], unsigned(bytes / unit)) &&
               mixed_aliases(fd, buffer, bytes);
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
    if (!deferred)
        puts("fsbench: verified");
    return 0;
}
} // namespace

int fsbench_main(int argc, char** argv) {
    return workload(argc, argv, nullptr);
}
#ifdef FSBENCH_STANDALONE
int main(int argc, char** argv) {
    return fsbench_main(argc, argv);
}
#endif

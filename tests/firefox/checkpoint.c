// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <tunix/capability.h>
#include <tunix/confinement.h>
#include <tunix/jit.h>
#include <tunix/sync.h>
#include <tunix/workload.h>
#include <unistd.h>

#define REQUIRE(expr)                                                                              \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "Firefox checkpoint failed at %d: %s (errno %d)\n", __LINE__, #expr,   \
                    errno);                                                                        \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static const char image[] = "/usr/bin/firefox-checkpoint";
static const uint64_t content =
    TU_ALLOW_PATHS | TU_ALLOW_MUTATE_PATHS | TU_ALLOW_SEND_FDS | TU_ALLOW_RECEIVE_FDS;

static unsigned long long micros(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

// A compiler's reserved address space must survive retirement without
// allowing partial or in-place replacement of executable storage.
static int compiler(int allowed) {
    REQUIRE(tunix_jit_available() == allowed);
    size_t page = getpagesize();
    unsigned char* arena = tunix_jit_reserve(4 * page);
    if (!allowed) {
        REQUIRE(arena == MAP_FAILED && errno == EACCES);
        return 0;
    }
    REQUIRE(arena != MAP_FAILED);
    unsigned char* entry = arena + page;
    REQUIRE(!tunix_jit_commit(entry, 2 * page));
    // ENDBR64, MOV EAX, 42, RET. A real CALL also exercises the shadow stack.
    static const unsigned char answer[] = {0xf3, 0x0f, 0x1e, 0xfa, 0xb8, 42, 0, 0, 0, 0xc3};
    memcpy(entry, answer, sizeof(answer));
    REQUIRE(!tunix_jit_publish(entry, 2 * page));
    REQUIRE(mprotect(entry, page, PROT_READ | PROT_WRITE) < 0);
    REQUIRE(tunix_jit_discard(entry, page) < 0 && tunix_jit_commit(entry, page) < 0);
    REQUIRE(((int (*)(void))entry)() == 42);
    REQUIRE(!tunix_jit_discard(entry, 2 * page));
    REQUIRE(!tunix_jit_commit(arena, 4 * page));
    REQUIRE(!entry[0]);
    REQUIRE(!tunix_jit_disable() && !tunix_jit_available());
    REQUIRE(tunix_jit_publish(arena, 4 * page) < 0);
    REQUIRE(!tunix_jit_discard(arena, 4 * page));
    REQUIRE(munmap(arena, 4 * page) == 0);
    return 0;
}

static int child(const char* host, int jit) {
    struct tunix_confinement policy;
    uintptr_t ssp = 0;
    __asm__ volatile("rdsspq %0" : "+r"(ssp));
    REQUIRE(ssp && !tunix_confinement_get(&policy));
    REQUIRE(policy.active && policy.domain && tunix_sync_usable_waits());
    REQUIRE(policy.allowed == (content | (jit ? TU_ALLOW_JIT : 0)));
    REQUIRE(compiler(jit) == 0);
    REQUIRE(!strcmp((char*)getauxval(AT_EXECFN), image));
    REQUIRE(open(host, O_RDONLY) < 0 && open("/etc/passwd", O_RDONLY) < 0);
    REQUIRE(open("/etc/fonts/fonts.conf", O_RDONLY) >= 0);
    REQUIRE(open("/etc/fonts/denied", O_WRONLY | O_CREAT, 0600) < 0);
    REQUIRE(open("/tmp/private", O_WRONLY | O_CREAT | O_EXCL, 0600) >= 0);
    REQUIRE(open("/dev/urandom", O_RDONLY) >= 0);
    REQUIRE(socket(AF_INET, SOCK_STREAM, 0) < 0);
    REQUIRE(fork() < 0);
    REQUIRE(execl(image, image, (char*)NULL) < 0);
    return 0;
}

static int verify(void) {
    // A page delegated as read-only stays read-only even when the owner
    // keeps an early writable mapping for the remainder of a transaction.
    int backing = memfd_create("worker", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    REQUIRE(backing >= 0 && !ftruncate(backing, 4096));
    char* write_page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, backing, 0);
    int reader = fcntl(backing, F_DUPFD_CLOEXEC, 0);
    REQUIRE(write_page != MAP_FAILED && reader >= 0);
    REQUIRE(!tunix_fd_rights_limit(reader, TU_RIGHT_READ | TU_RIGHT_STAT | TU_RIGHT_SEEK |
                                               TU_RIGHT_MAP_READ | TU_RIGHT_TRANSFER));
    REQUIRE(!fcntl(backing, F_ADD_SEALS,
                   F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL | F_SEAL_FUTURE_WRITE));
    REQUIRE(write(reader, "x", 1) < 0 && ftruncate(reader, 0) < 0);
    REQUIRE(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, reader, 0) == MAP_FAILED);
    char* read_page = mmap(NULL, 4096, PROT_READ, MAP_SHARED, reader, 0);
    REQUIRE(read_page != MAP_FAILED && mprotect(read_page, 4096, PROT_READ | PROT_WRITE) < 0);
    write_page[0] = 't';
    REQUIRE(read_page[0] == 't');
    munmap(read_page, 4096);
    munmap(write_page, 4096);
    close(reader);
    close(backing);

    struct tunix_worker_library libc = {
        "/lib/libc.so.1", open("/lib/libc.so.1", O_TUNIX_IMAGE_SOURCE | O_CLOEXEC), 0};
    struct tunix_worker_directory fonts = {"/etc/fonts",
                                           open("/etc/fonts", O_DIRECTORY | O_CLOEXEC), 0};
    struct tunix_worker_fd diag = {STDERR_FILENO, STDERR_FILENO, TU_RIGHT_WRITE};
    char* arguments[] = {"misleading-argv-zero", "--child", getenv("HOME"), NULL};
    tunix_worker_view view = {
        .base = {.version = TU_CONFINEMENT_VERSION,
                 .size = sizeof(view),
                 .executable = open(image, O_EXEC | O_CLOEXEC),
                 .interpreter = open("/lib/ld-tunix.so", O_EXEC | O_CLOEXEC),
                 .mounts = open("/usr/share/firefox-esr/worker-root", O_DIRECTORY | O_CLOEXEC),
                 .flags = TU_WORKER_ROOT_FD | TU_WORKER_PRIVATE_VIEW | TU_WORKER_DEVICES |
                          TU_WORKER_SCRATCH,
                 .argv = arguments,
                 .descriptors = &diag,
                 .descriptor_count = 1,
                 .libraries = &libc,
                 .library_count = 1},
        .program = image,
        .directories = &fonts,
        .directory_count = 1,
        .working_directory = "/tmp"};
    struct tunix_workload_limits job = {.version = TUNIX_WORKLOAD_VERSION, .size = sizeof(job)};
    view.base.allowed = content | TU_ALLOW_EXEC;
    REQUIRE(tunix_worker_spawn_limited(&view.base, &job) < 0 && errno == EINVAL);
    view.base.allowed = content | TU_ALLOW_LOCAL_NAMES;
    REQUIRE(tunix_worker_spawn_limited(&view.base, &job) < 0 && errno == EINVAL);
    for (int n = 0; n < 2; ++n) {
        arguments[1] = n ? "--child-jit" : "--child";
        view.base.allowed = content | (n ? TU_ALLOW_JIT : 0);
        int pid = tunix_worker_spawn_limited(&view.base, &job);
        int status;
        REQUIRE(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                WEXITSTATUS(status) == 0);
    }
    printf("Firefox isolated views, shadow stacks, file rights and scratch retirement passed\n");
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 1)
        return verify();
    if (argc == 3 && !strcmp(argv[1], "--child"))
        return child(argv[2], 0);
    if (argc == 3 && !strcmp(argv[1], "--child-jit"))
        return child(argv[2], 1);
    if (argc >= 3 && !strcmp(argv[1], "--no-jit")) {
        REQUIRE(!tunix_jit_disable());
        execv(argv[2], argv + 2);
        return 1;
    }

    // Include parent startup, IPC, rendering, PNG encoding and profile
    // shutdown. This is a process lifetime measurement, not page-load time.
    const unsigned long long start = micros();
    int pid = fork();
    REQUIRE(pid >= 0);
    if (!pid) {
        execv(argv[1], argv + 1);
        _exit(127);
    }
    int status;
    REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    printf("Firefox lifecycle_us=%llu\n", micros() - start);
    return 0;
}

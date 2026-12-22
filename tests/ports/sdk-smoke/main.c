// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <dlfcn.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <time.h>
#include <tunix/sysctl.h>
#include <tunix/capability.h>
#include <unistd.h>

extern int private_value(void);
extern void* library_allocate(void);
extern int* library_errno(void);
static int (*value)(void);

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("SDK failure at %d\n", __LINE__);                                               \
            return 70;                                                                             \
        }                                                                                          \
    } while (0)

static void* thread(void* argument) {
    (void)argument;
    return (void*)(long)(value() == 17 && value() == 18);
}

static unsigned long long metric(const char* name) {
    struct tunix_sysctl_request request = {
        .version = TUNIX_SYSCTL_VERSION,
        .bytes = sizeof(request),
        .operation = TU_SYSCTL_READ,
    };
    strcpy(request.name, name);
    return tunix_sysctl(&request) ? 0 : request.value;
}

static unsigned long long now(void) {
    struct timespec time;
    return clock_gettime(CLOCK_MONOTONIC, &time)
               ? 0
               : (unsigned long long)time.tv_sec * 1000000000 + time.tv_nsec;
}

/* Exercise Bash's synthetic /dev/tcp and /dev/udp names against real guest
 * loopback sockets. Binding port zero keeps concurrent listeners independent. */
static int bash_socket(int tcp) {
    struct sockaddr_in v4 = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct sockaddr_in6 v6 = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
    struct sockaddr* address = tcp ? (struct sockaddr*)&v6 : (struct sockaddr*)&v4;
    socklen_t length = tcp ? sizeof(v6) : sizeof(v4);
    int listener =
        socket(tcp ? AF_INET6 : AF_INET, (tcp ? SOCK_STREAM : SOCK_DGRAM) | SOCK_CLOEXEC, 0);
    CHECK(listener >= 0 && !bind(listener, address, length) &&
          !getsockname(listener, address, &length));
    CHECK(!tcp || !listen(listener, 1));
    char command[96];
    snprintf(command, sizeof(command), "printf ping >/dev/%s/%s/%u", tcp ? "tcp" : "udp",
             tcp ? "::1" : "127.0.0.1", ntohs(tcp ? v6.sin6_port : v4.sin_port));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        execl("/usr/bin/bash", "bash", "-c", command, (char*)NULL);
        _exit(74);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    struct pollfd ready = {listener, POLLIN, 0};
    CHECK(poll(&ready, 1, 5000) == 1);
    int fd = tcp ? accept(listener, NULL, NULL) : listener;
    char bytes[5] = {0};
    CHECK(fd >= 0);
    size_t used = 0;
    do {
        ssize_t count = read(fd, bytes + used, sizeof(bytes) - used);
        CHECK(count >= 0);
        if (!count)
            break;
        used += count;
    } while (tcp && used < sizeof(bytes));
    CHECK(used == 4 && !memcmp(bytes, "ping", 4));
    if (tcp)
        close(fd);
    close(listener);
    return 0;
}

static int alias_authority(void) {
    int directory = open("/dev/fd", O_RDONLY | O_DIRECTORY);
    int scratch = open("/tmp/alias-source", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(directory >= 0 && scratch >= 0 && !unlink("/tmp/alias-source"));
    CHECK(write(scratch, "xy", 2) == 2 && !lseek(scratch, 0, SEEK_SET));
    char slot[24];
    snprintf(slot, sizeof(slot), "%d", scratch);
    int alias = openat(directory, slot, O_RDONLY);
    char byte;
    CHECK(alias >= 0 && read(alias, &byte, 1) == 1 && byte == 'x');
    CHECK(read(scratch, &byte, 1) == 1 && byte == 'y');
    CHECK(write(alias, "z", 1) < 0 && errno == EPERM);
    CHECK(!close(alias));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (tunix_cap_enter() || open("/dev/stdin", O_RDONLY) >= 0 || errno != EPERM)
            _exit(1);
        alias = openat(directory, slot, O_RDONLY);
        _exit(alias < 0 || close(alias));
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!close(directory) && !close(scratch));
    return 0;
}

static void alarm_handler(int sig) {
    (void)sig;
}

static int named_fifo(void) {
    const char* name = "/tmp/sdk-fifo";
    CHECK(!mkfifo(name, 0600));
    struct stat st;
    CHECK(!stat(name, &st) && S_ISFIFO(st.st_mode));
    CHECK(open(name, O_WRONLY | O_NONBLOCK) < 0 && errno == ENXIO);
    int reader = open(name, O_RDONLY | O_NONBLOCK);
    char data[4];
    CHECK(reader >= 0 && read(reader, data, sizeof(data)) == 0);
    struct pollfd poller = {reader, POLLIN, 0};
    CHECK(!poll(&poller, 1, 0));
    int writer = open(name, O_WRONLY);
    CHECK(writer >= 0 && read(reader, data, sizeof(data)) < 0 && errno == EAGAIN);
    CHECK(fcntl(reader, F_GETPIPE_SZ) == 65536);
    CHECK(fcntl(writer, F_SETPIPE_SZ, 8192) == 8192);
    CHECK(fcntl(reader, F_GETPIPE_SZ) == 8192);
    CHECK(!unlink(name) && write(writer, "fifo", 4) == 4 && !close(writer));
    CHECK(poll(&poller, 1, 0) == 1 && (poller.revents & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP));
    CHECK(lseek(reader, 0, SEEK_SET) < 0 && errno == ESPIPE);
    CHECK(read(reader, data, 4) == 4 && !memcmp(data, "fifo", 4));
    CHECK(!read(reader, data, 1) && !close(reader));
    CHECK(!mkfifo(name, 0600));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        writer = open(name, O_WRONLY);
        _exit(writer >= 0 && write(writer, "new", 3) == 3 ? 0 : 1);
    }
    reader = open(name, O_RDONLY);
    CHECK(reader >= 0 && read(reader, data, 3) == 3 && !memcmp(data, "new", 3));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!close(reader));
    struct sigaction act = {0}, old;
    act.sa_handler = alarm_handler;
    CHECK(!sigaction(SIGALRM, &act, &old));
    alarm(1);
    CHECK(open(name, O_RDONLY) < 0 && errno == EINTR);
    CHECK(!sigaction(SIGALRM, &old, NULL));
    CHECK(open(name, O_WRONLY | O_NONBLOCK) < 0 && errno == ENXIO);
    reader = open(name, O_RDONLY | O_NONBLOCK);
    writer = open(name, O_WRONLY);
    CHECK(reader >= 0 && writer >= 0 && !close(reader));
    act.sa_handler = SIG_IGN;
    CHECK(!sigaction(SIGPIPE, &act, &old));
    CHECK(write(writer, "x", 1) < 0 && errno == EPIPE);
    CHECK(!sigaction(SIGPIPE, &old, NULL) && !close(writer) && !unlink(name));
    return 0;
}

/* Run identical single-task traffic through each endpoint type. This isolates
 * ring and syscall overhead from scheduler wake latency. */
static int measure_pipe(int reader, int writer, const char* kind) {
    char sent[4096] = {42}, received[4096];
    unsigned long long start = now();
    for (unsigned i = 0; i < 1024; ++i) {
        if (write(writer, sent, sizeof(sent)) != sizeof(sent) ||
            read(reader, received, sizeof(received)) != sizeof(received))
            return 1;
    }
    printf("SDK pipe %s: 4 MiB elapsed_ns=%llu\n", kind, now() - start);
    return memcmp(sent, received, sizeof(sent));
}

static int pipe_benchmark(void) {
    int bench[2];
    CHECK(!pipe(bench) && !measure_pipe(bench[0], bench[1], "anonymous"));
    CHECK(!close(bench[0]) && !close(bench[1]));
    CHECK(!mkfifo("/tmp/bench-fifo", 0600));
    bench[0] = open("/tmp/bench-fifo", O_RDWR);
    CHECK(bench[0] >= 0 && !measure_pipe(bench[0], bench[0], "named"));
    CHECK(!close(bench[0]) && !unlink("/tmp/bench-fifo"));
    return 0;
}

int main(int argc, char** argv) {
    CHECK(private_value() == 58 && dlvsym(RTLD_DEFAULT, "private_value", "PRIVATE_1"));
    Dl_info info;
    CHECK(dladdr((void*)private_value, &info) &&
          !strcmp(info.dli_fname, "/usr/lib/sdk-test/libsdkprivate.so"));
    if (argc == 2 && !strcmp(argv[1], "--pipe-benchmark")) {
        for (unsigned i = 0; i < 5; ++i)
            CHECK(!pipe_benchmark());
        puts("SDK pipe benchmark passed");
        return 0;
    }
    CHECK(!alias_authority() && !named_fifo());
    int pipefd[2];
    CHECK(!pipe(pipefd));
    char path[32];
    snprintf(path, sizeof(path), "/dev/fd/%d", pipefd[0]);
    CHECK(open(path, O_WRONLY) < 0 && errno == EACCES);
    CHECK(!tunix_fd_rights_limit(pipefd[0], TU_RIGHT_READ));
    int alias = open(path, O_RDONLY | O_CLOEXEC);
    uint64_t mask;
    CHECK(alias >= 0 && fcntl(alias, F_GETFD) == FD_CLOEXEC);
    CHECK(!tunix_fd_rights_get(alias, &mask) && mask == TU_RIGHT_READ);
    CHECK(!close(pipefd[0]) && !close(pipefd[1]));
    char eof;
    CHECK(!read(alias, &eof, 1) && !close(alias));
    CHECK(open(path, O_RDONLY) < 0 && errno == ENOENT);
    FILE* scratch = tmpfile();
    struct stat scratch_stat;
    CHECK(scratch && !fstat(fileno(scratch), &scratch_stat));
    CHECK(scratch_stat.st_nlink == 0 && (scratch_stat.st_mode & 0777) == 0600);
    CHECK(fputs("anonymous scratch", scratch) >= 0 && !fseek(scratch, 0, SEEK_SET));
    char scratch_text[32];
    CHECK(fgets(scratch_text, sizeof(scratch_text), scratch) &&
          !strcmp(scratch_text, "anonymous scratch") && !fclose(scratch));
    CHECK(library_errno() == &errno);
    void* memory = library_allocate();
    CHECK(memory);
    free(memory);
    void* (*copy)(void*, const void*, size_t) =
        (void* (*)(void*, const void*, size_t))dlsym(RTLD_DEFAULT, "memcpy");
    char bytes[96];
    CHECK(copy && copy(bytes, "native IFUNC", 13) == bytes && !strcmp(bytes, "native IFUNC"));
    int source = open("/usr/lib/sdk-test/plugin.so", O_RDONLY | O_CLOEXEC | O_TUNIX_IMAGE_SOURCE);
    struct stat source_stat;
    CHECK(source >= 0 && !fstat(source, &source_stat));
    unsigned char* view = mmap(NULL, source_stat.st_size, PROT_READ, MAP_PRIVATE, source, 0);
    CHECK(view != MAP_FAILED && view[0] == 0x7f);
    errno = 0;
    CHECK(mprotect(view, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    CHECK(tunix_syscall6(TU_IMAGE_MAP, source, 1, 0, 0, 0, 0) == -TU_EINVAL);
    uint64_t rights = 0;
    CHECK(!tunix_fd_rights_get(source, &rights));
    CHECK(!tunix_fd_rights_limit(source, rights & ~TU_RIGHT_MAP_READ));
    CHECK(tunix_syscall6(TU_IMAGE_MAP, source, 0, 0, 0, 0, 0) == -TU_EPERM);
    CHECK(!close(source) && view[0] == 0x7f); /* Mappings retain their own lease. */
    CHECK(!munmap(view, source_stat.st_size));
    source = open("/usr/lib/sdk-test/plugin.so", O_RDONLY | O_CLOEXEC);
    CHECK(source >= 0 && tunix_syscall6(TU_IMAGE_MAP, source, 0, 0, 0, 0, 0) == -TU_ENOTSUP);
    CHECK(!close(source));
    const unsigned long long cold_faults = metric("vm.image_shared_faults");
    void* handle = dlopen("/usr/lib/sdk-test/plugin.so", RTLD_NOW);
    if (!handle)
        printf("SDK loader: %s\n", dlerror());
    CHECK(handle);
    errno = 0;
    CHECK(open("/usr/lib/sdk-test/plugin.so", O_WRONLY) == -1 && errno == ETXTBSY);
    value = (int (*)(void))dlsym(handle, "plugin_value");
    int* (*plugin_errno)(void) = (int* (*)(void))dlsym(handle, "plugin_errno");
    CHECK(value && plugin_errno && plugin_errno() == &errno);
    CHECK(value() == 17);
    pthread_t worker;
    void* result;
    CHECK(!pthread_create(&worker, NULL, thread, NULL));
    CHECK(!pthread_join(worker, &result) && result == (void*)1);
    CHECK(value() == 18);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        char* args[] = {"/usr/bin/sdk-static", NULL};
        execv(args[0], args);
        _exit(73);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    int (*page)(unsigned) = (int (*)(unsigned))dlsym(handle, "plugin_page");
    int (*bss)(int) = (int (*)(int))dlsym(handle, "plugin_bss");
    CHECK(page && bss && page(0) == 0x12 && page(255) == 0x34 && bss(-1) == 0);
    CHECK(metric("vm.image_shared_faults") - cold_faults < 128);
    CHECK(bss(7) == 7);
    const unsigned long long shared_before = metric("vm.image_shared_faults");
    const unsigned long long private_before = metric("vm.image_private_faults");
    unsigned long long elapsed = 0;
    for (unsigned repeat = 0; repeat < 8; ++repeat) {
        int ready[2], release[2];
        CHECK(!pipe(ready) && !pipe(release));
        char ready_fd[16], release_fd[16];
        snprintf(ready_fd, sizeof(ready_fd), "%d", ready[1]);
        snprintf(release_fd, sizeof(release_fd), "%d", release[0]);
        const unsigned long long start = now();
        child = fork();
        CHECK(child >= 0);
        if (!child) {
            close(ready[0]);
            close(release[1]);
            char* args[] = {"/usr/bin/sdk-leaf", ready_fd, release_fd, NULL};
            execv(args[0], args);
            _exit(84);
        }
        close(ready[1]);
        close(release[0]);
        char byte;
        CHECK(read(ready[0], &byte, 1) == 1 && byte == 'x');
        elapsed += now() - start;
        CHECK(bss(-1) == 7); /* Child relocations/BSS never modify the parent. */
        CHECK(write(release[1], &byte, 1) == 1);
        close(ready[0]);
        close(release[1]);
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    }
    const unsigned long long shared = metric("vm.image_shared_faults") - shared_before;
    const unsigned long long private_pages = metric("vm.image_private_faults") - private_before;
    CHECK(shared > 0 && private_pages < 8 * 128);
    printf("SDK demand images: execs=8 mean_ns=%llu shared_faults=%llu private_faults=%llu\n",
           elapsed / 8, shared, private_pages);
    CHECK(!dlclose(handle));
    if (!access("/usr/bin/bash", X_OK)) {
        child = fork();
        CHECK(child >= 0);
        if (!child) {
            char* args[] = {"/usr/bin/bash", "-c", "v=ok; test \"$v\" = ok", NULL};
            execv(args[0], args);
            _exit(74);
        }
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        CHECK(!bash_socket(0) && !bash_socket(1));
        puts("SDK packaged Bash passed");
    }
    puts("SDK shared libc TLS fork IFUNC module passed");
    return 0;
}

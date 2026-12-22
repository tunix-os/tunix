// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <arpa/inet.h>
#include <errno.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <tunix/ipc.h>
#include <tunix/cap_profile.h>
#include <tunix/jit.h>
#include <tunix/compatibility.h>
#include <tunix/user_service.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test)                                                                                \
    do {                                                                                           \
        if (!(test)) {                                                                             \
            fprintf(stderr, "cap-bind:%d errno=%d\n", __LINE__, errno);                            \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static int bind_error(int type, unsigned port) {
    int fd = socket(AF_INET, type, 0);
    if (fd < 0)
        return errno;
    struct sockaddr_in address = {
        .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int error = bind(fd, (struct sockaddr*)&address, sizeof(address)) ? errno : 0;
    close(fd);
    return error;
}

static int remote_probe(void) {
    int ns = tunix_namespace_compat(TU_CAP_PROFILE_SCOPE);
    CHECK(ns >= 0 && !close(ns));
    int fd = tunix_service_connect(TU_CAP_PROFILE_SCOPE, "users", O_CLOEXEC | O_NONBLOCK);
    CHECK(fd >= 0);
    struct tunix_user_request request = {.version = TUNIX_USER_VERSION,
                                         .size = sizeof(request),
                                         .sequence = 1,
                                         .operation = TU_USER_STATUS};
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid)
        _exit(write(fd, &request, sizeof(request)) < 0 && errno == EPERM ? 0 : 1);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    struct tunix_user_reply reply;
    struct pollfd pollfd = {fd, POLLIN, 0};
    CHECK(write(fd, &request, sizeof(request)) == sizeof(request));
    CHECK(poll(&pollfd, 1, 10000) == 1 && read(fd, &reply, sizeof(reply)) == sizeof(reply));
    CHECK(reply.sequence == 1 && reply.error == EPERM);
    request.sequence++;
    request.operation = TU_USER_AUTHENTICATE;
    request.purpose = TU_USER_LOGIN;
    strcpy(request.name, "missing-cap-fixture");
    strcpy(request.password, "disposable-incorrect");
    CHECK(write(fd, &request, sizeof(request)) == sizeof(request));
    CHECK(poll(&pollfd, 1, 10000) == 1 && read(fd, &reply, sizeof(reply)) == sizeof(reply));
    CHECK(reply.sequence == 2 && reply.error == EACCES);
    close(fd);
    puts("remote authentication scope passed");
    return 0;
}

int main(int argc, char** argv) {
    if (!getuid()) {
        CHECK(!setgid(1001) && !setuid(1001));
        CHECK(bind_error(SOCK_STREAM, 22) == EACCES);
        puts("ordinary non-root bind denied");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--remote-probe"))
        return remote_probe();
    if (argc == 2 && !strcmp(argv[1], "--late-module")) {
        puts("late module client ready");
        fflush(stdout);
        for (int i = 0; access("/home/cap-module-replaced", F_OK) && i < 300; ++i)
            usleep(100000);
        CHECK(!access("/home/cap-module-replaced", F_OK));
        CHECK(dlopen("libcap-fixture.so", RTLD_NOW) == NULL);
        puts("replacement module denied");
        fflush(stdout);
        for (int i = 0; access("/home/cap-module-restored", F_OK) && i < 300; ++i)
            usleep(100000);
        CHECK(!access("/home/cap-module-restored", F_OK));
        void* module = dlopen("libcap-fixture.so", RTLD_NOW);
        CHECK(module != NULL);
        int (*value)(void) = (int (*)(void))dlsym(module, "cap_module_value");
        CHECK(value && value() == 73);
        CHECK(!dlclose(module));
        puts("approved late module loaded");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--contended")) {
        for (int i = 0; i < 16; ++i) {
            int error = bind_error(SOCK_STREAM, 22);
            CHECK(!error || error == EADDRINUSE);
            CHECK(bind_error(SOCK_STREAM, 23) == EACCES);
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--revoke-probe")) {
        CHECK(!bind_error(SOCK_STREAM, 22));
        CHECK(tunix_jit_available());
        void* draft = tunix_jit_allocate(4096);
        void* code = tunix_jit_allocate(4096);
        CHECK(draft != MAP_FAILED && code != MAP_FAILED);
        CHECK(mprotect(code, 4096, PROT_EXEC | PROT_READ) == -1 && errno == EACCES);
        CHECK(!tunix_jit_publish(code, 4096));
        CHECK(mprotect(code, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
        CHECK(!munmap(code, 4096));
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child)
            _exit(!tunix_jit_available() && tunix_jit_publish(draft, 4096) == -1 && errno == EACCES
                      ? 0
                      : 1);
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        puts("capability holder ready");
        fflush(stdout);
        for (int i = 0; access("/home/cap-release", F_OK) && i < 300; ++i)
            usleep(100000);
        CHECK(!access("/home/cap-release", F_OK));
        CHECK(bind_error(SOCK_STREAM, 22) == EACCES);
        CHECK(!tunix_jit_available() && tunix_jit_allocate(4096) == MAP_FAILED && errno == EACCES);
        CHECK(tunix_jit_publish(draft, 4096) == -1 && errno == EACCES);
        CHECK(!munmap(draft, 4096));
        puts("live grant revoked");
        return 0;
    }
    CHECK(argc == 1);
    CHECK(!tunix_jit_available() && tunix_jit_allocate(4096) == MAP_FAILED && errno == EACCES);
    CHECK(tunix_service_connect(TU_CAP_PROFILE_SCOPE, "users", O_NONBLOCK) == -1 && errno == EPERM);
    int source = open("/usr/bin/profile-run", O_RDONLY | O_CLOEXEC | O_TUNIX_IMAGE_SOURCE);
    CHECK(source >= 0 && tunix_syscall6(TU_IMAGE_MAP, source, 0, 0, 0, 0, 0) == -EACCES);
    close(source);
    CHECK(getuid() == 1001 && geteuid() == 1001 && getgid() == 1001);
    CHECK(bind_error(SOCK_STREAM, 23) == EACCES);
    CHECK(bind_error(SOCK_DGRAM, 22) == EACCES);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid)
        _exit(bind_error(SOCK_STREAM, 22) == EACCES ? 0 : 1);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    void* data = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(data != MAP_FAILED);
    CHECK(mprotect(data, 4096, PROT_READ | PROT_EXEC) == -1 && errno == EACCES);
    CHECK(!munmap(data, 4096));
    CHECK(bind_error(SOCK_STREAM, 22) == 0);
    puts("profiled non-root TCP/22 passed");
    return 0;
}

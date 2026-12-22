// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Disk-only test executable. The fixture enters through an ordinary first-boot
// login. There is no privileged runner or test-only admission path in user-srv.
#include "../services/user/client.hpp"
#include <tunix/account_exec.h>
#include <tunix/capability.h>
#include <tunix/login.h>
#include <tunix/service.h>
#include <tunix.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

namespace {
using service::users::Client;

void verify(bool condition, const char* what) {
    if (!condition) {
        dprintf(2, "account probe failed: %s (errno %d)\n", what, errno);
        _exit(1);
    }
}

long call(unsigned operation, const void* address = nullptr) {
    return tunix_syscall6(TU_LOGIN_CONTROL, operation, uintptr_t(address), 0, 0, 0, 0);
}

unsigned long long time_ns() {
    timespec now{};
    verify(!clock_gettime(CLOCK_MONOTONIC, &now), "clock");
    return 1000000000ull * now.tv_sec + now.tv_nsec;
}

void wait_for(pid_t child, int code) {
    int status;
    verify(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
               WEXITSTATUS(status) == code,
           "child status");
}

void target(const char* name) {
    tunix_login_identity login{};
    login.version = TUNIX_LOGIN_VERSION;
    login.size = sizeof(login);
    uid_t u, e, s;
    gid_t g, eg, sg, group;
    uint64_t rights;
    verify(!strcmp(name, "immutable"), "sealed argv");
    verify(!getresuid(&u, &e, &s) && !(u | e | s) && !getresgid(&g, &eg, &sg) && !(g | eg | sg) &&
               getgroups(1, &group) == 1 && !group,
           "complete root credentials");
    verify(!tunix_login_control(TU_LOGIN_GET, &login) && login.identity && login.uid == 1000 &&
               !strcmp(login.name, "tester"),
           "original login retained");
    verify(getauxval(AT_SECURE) == 1 && !getenv("LD_PRELOAD") && !getenv("DANGER") &&
               getenv("USER") && !strcmp(getenv("USER"), "root") && getenv("HOME") &&
               !strcmp(getenv("HOME"), "/root") && umask(0) == 0022,
           "secure environment");
    verify(fcntl(77, F_GETFD) < 0 && errno == EBADF && !tunix_device_rights_get(&rights) &&
               !rights && tunix_service_role() == TU_ROLE_NONE,
           "dropped grants");
    verify(call(TU_LOGIN_EXEC) == -EPERM, "decision consumed");
    _exit(42);
}

void library_aliases() {
    verify(getuid() == 0 && getauxval(AT_SECURE), "secure loader context");
    constexpr auto path = "/root/library.so.1";
    constexpr auto file = "/root/library.so.1.2";
    constexpr auto sibling = "library.so.1.2";
    const int fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0644);
    verify(fd >= 0 && write(fd, "source", 6) == 6 && !close(fd), "library source");
    verify(!symlink(sibling, path), "SONAME link");
    auto reject = [&](int flags, const char* reason) {
        verify(open(path, flags) < 0 && errno == EACCES, reason);
    };
    reject(O_TUNIX_IMAGE, "other secure opens remain strict");
    reject(O_TUNIX_IMAGE_SOURCE | O_NOFOLLOW, "nofollow");
    verify(!chmod(file, 0664), "change library permissions");
    reject(O_TUNIX_IMAGE_SOURCE, "writable library");
    verify(!chmod(file, 0644) && !lchown(path, 1000, 1000), "change link owner");
    reject(O_TUNIX_IMAGE_SOURCE, "untrusted link");
    verify(!unlink(path) && !symlink(file, path), "absolute alias");
    reject(O_TUNIX_IMAGE_SOURCE, "absolute alias refused");
    verify(!unlink(path) && !symlink("../root/library.so.1.2", path), "escaping alias");
    reject(O_TUNIX_IMAGE_SOURCE, "directory traversal refused");
    // Last close queues lease retirement. Test permission changes *before*
    // a successful image open so they cannot race the reaper and hit ETXTBSY.
    verify(!unlink(path) && !symlink(sibling, path), "restore SONAME link");
    const int image = open(path, O_TUNIX_IMAGE_SOURCE);
    verify(image >= 0 && !close(image), "trusted SONAME source");
    verify(!unlink(path) && !unlink(file), "remove temporary library");
    puts("secure aliases passed");
}

struct Request {
    char path[64] = "/usr/bin/account-probe";
    char word[32] = "immutable";
    const char* args[3]{path, word, nullptr};
    const char* env[2]{"TERM=tunix", nullptr};
    tunix_account_request wire{};

    Request() {
        wire.version = TUNIX_ACCOUNT_EXEC_VERSION;
        wire.size = sizeof(wire);
        wire.purpose = TU_USER_SUDO;
        wire.path = uintptr_t(path);
        wire.argv = uintptr_t(args);
        wire.environment = uintptr_t(env);
        wire.storage = -1;
        strcpy(wire.name, "root");
    }

    long prepare() {
        return call(TU_LOGIN_PREPARE, &wire);
    }
};

int authorize(Client& client, long serial) {
    tunix_user_request request{};
    request.operation = TU_USER_EXEC;
    request.revision = serial;
    tunix_user_reply reply{};
    verify(!client.call(request, reply), "private control exchange");
    return reply.error ? reply.error : reply.flags ? EACCES : 0;
}

void publish(Request& request) {
    Client client;
    const auto serial = request.prepare();
    verify(serial > 0 && !client.connect_login() && !authorize(client, serial), "cached approval");
}

int refused_clone(void*) {
    Request request;
    const auto result = request.prepare();
    return result == -EBUSY || result == -EPERM ? 0 : 1;
}

void script(const char* path) {
    const int file = open(path, O_WRONLY | O_CREAT | O_EXCL, 0700);
    constexpr char bytes[] = "#!/bin/sh\nexit 113\n";
    verify(file >= 0 && write(file, bytes, sizeof(bytes) - 1) == sizeof(bytes) - 1 && !close(file),
           "create test executable");
}

void check_boundaries() {
    verify(call(TU_LOGIN_REVIEW) == -EPERM && call(TU_LOGIN_APPROVE) == -EPERM &&
               call(TU_LOGIN_REVOKE) == -EPERM,
           "provider-only operations");
    Request request;
    request.env[0] = "LD_PRELOAD=/tmp/object";
    verify(request.prepare() == -EINVAL, "environment constraints");
    request.env[0] = "TERM=tunix";
    verify(request.prepare() > 0 && call(TU_LOGIN_EXEC) < 0 && call(TU_LOGIN_EXEC) == -EPERM,
           "no launch from preparation alone");

    Client client;
    verify(!client.connect_login(), "connect");
    const auto borrower = fork();
    if (!borrower) {
        tunix_user_request status{};
        tunix_user_reply response{};
        status.operation = TU_USER_STATUS;
        verify(client.call(status, response) < 0 && (errno == EPERM || errno == EBADF),
               "borrowed account conversation");
        _exit(0);
    }
    wait_for(borrower, 0);
    const long serial = request.prepare();
    tunix_user_request unsolicited{};
    unsolicited.operation = TU_USER_EXEC;
    unsolicited.revision = serial;
    unsolicited.flags = TU_USER_VERIFY;
    tunix_user_reply reply{};
    verify(!client.call(unsolicited, reply) && reply.error == ESTALE, "unsolicited password");
    unsolicited.flags = 0;
    strcpy(unsolicited.name, "root");
    verify(!client.call(unsolicited, reply) && reply.error == EINVAL, "duplicate target");
    verify(call(TU_LOGIN_DISCARD, &request.wire) == -EINVAL, "discard has no arguments");
    verify(serial > 0 && !call(TU_LOGIN_DISCARD) && request.prepare() > 0 &&
               authorize(client, serial) == ESTALE,
           "replacement serial");
    request.wire.flags = TU_ACCOUNT_SHELL;
    const auto other = request.prepare();
    verify(other > 0 && authorize(client, other) == ESTALE && call(TU_LOGIN_EXEC) == -ESTALE,
           "shell request must use the account's configured shell");
    request.wire.flags = 0;
    publish(request);
    auto child = fork();
    if (!child) {
        verify(call(TU_LOGIN_EXEC) == -EPERM, "forked approval");
        _exit(0);
    }
    wait_for(child, 0);
    verify(!call(TU_LOGIN_DISCARD) && call(TU_LOGIN_EXEC) == -EPERM, "canceled approval");

    // Scope descriptors are looked up by kind. A valid account directory
    // is still the wrong authority to supply as storage discovery.
    const auto directory = call(TU_LOGIN_USERS);
    verify(directory >= 3, "account scope");
    request.wire.storage = int(directory);
    publish(request);
    verify(call(TU_LOGIN_EXEC) == -EPERM && call(TU_LOGIN_EXEC) == -EPERM,
           "wrong storage directory");
    close(int(directory));
    request.wire.storage = -1;

    // The name still resolves, but a second executable now occupies it.
    Request changed;
    strcpy(changed.path, "./account-selected");
    script(changed.path);
    script("./account-other");
    publish(changed);
    verify(!rename("./account-other", changed.path) && call(TU_LOGIN_EXEC) == -ESTALE &&
               !unlink(changed.path),
           "replaced executable");

    // A failure during commit must also burn the approval, including a
    // descriptor replaced then restored by a cooperating caller.
    publish(request);
    const int saved = dup(0);
    const int null = open("/dev/null", O_RDONLY);
    verify(saved >= 3 && null >= 3 && !dup2(null, 0) && call(TU_LOGIN_EXEC) == -ESTALE &&
               !dup2(saved, 0) && call(TU_LOGIN_EXEC) == -EPERM,
           "standard stream substitution");
    close(null);
    close(saved);

    // An arbitrary packet endpoint in a standard slot is not a byte stream.
    // Only the trusted PTY monitor can inherit an anonymous relay pair.
    int pair[2];
    const int original = dup(0);
    verify(original >= 3 && !socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) && !dup2(pair[0], 0) &&
               request.prepare() == -EPERM && !dup2(original, 0),
           "descriptor authority");
    close(pair[0]);
    close(pair[1]);
    close(original);

    constexpr unsigned long modes[] = {TU_CLONE_VM, TU_CLONE_FILES, TU_CLONE_NEWNS};
    const size_t stack_size = 65536;
    auto* stack = static_cast<char*>(
        mmap(nullptr, stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    verify(stack != MAP_FAILED, "clone stack");
    for (auto flags : modes)
        wait_for(clone(refused_clone, stack + stack_size, flags | SIGCHLD, nullptr, nullptr,
                       nullptr, nullptr),
                 0);
    verify(!munmap(stack, stack_size), "clone retirement");

    child = fork();
    if (!child) {
        publish(request);
        execl(request.path, request.path, "unrelated", (char*)nullptr);
        _exit(1);
    }
    wait_for(child, 0);

    child = fork();
    if (!child) {
        publish(request);
        verify(!tunix_cap_enter() && call(TU_LOGIN_EXEC) < 0 && request.prepare() < 0,
               "capability mode");
        _exit(0);
    }
    wait_for(child, 0);

    child = fork();
    if (!child) {
        publish(request);
        verify(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) && call(TU_LOGIN_EXEC) < 0 &&
                   call(TU_LOGIN_USERS) < 0 && request.prepare() < 0,
               "no new privileges");
        _exit(0);
    }
    wait_for(child, 0);

    // Real foreground transitions invalidate pending approvals even when the
    // same group gets its terminal back. The session's timestamp stays usable.
    int gate[2];
    verify(!pipe(gate), "group gate");
    child = fork();
    if (!child) {
        close(gate[1]);
        char byte;
        read(gate[0], &byte, 1);
        _exit(0);
    }
    close(gate[0]);
    verify(child > 0 && !setpgid(child, child), "foreground helper");
    publish(request);
    signal(SIGTTOU, SIG_IGN);
    verify(!tcsetpgrp(0, child) && !tcsetpgrp(0, getpgrp()), "handoff and return");
    signal(SIGTTOU, SIG_DFL);
    close(gate[1]);
    wait_for(child, 0);
    verify(call(TU_LOGIN_EXEC) == -ESTALE, "stale foreground");
}

void exercise() {
    verify(getuid() == 1000, "unprivileged parent");
    check_boundaries();
    verify(dup2(1, 77) == 77 && !setenv("DANGER", "discard", 1) &&
               !setenv("LD_PRELOAD", "discard", 1),
           "caller state");
    umask(0077);
    constexpr unsigned samples = 32;
    const auto start = time_ns();
    for (unsigned i = 0; i < samples; ++i) {
        const auto child = fork();
        if (!child) {
            Request request;
            publish(request);
            strcpy(request.word, "mutated");
            strcpy(request.path, "/does-not-exist");
            const long failure = call(TU_LOGIN_EXEC);
            dprintf(2, "account launch returned %ld\n", failure);
            _exit(1);
        }
        wait_for(child, 42);
    }
    const auto elapsed = time_ns() - start;

    // Repeat the same target through the actual CLI, with the relay, monitor,
    // command group and PTY. Neither interval includes password verification.
    termios before{}, after{};
    verify(!tcgetattr(0, &before), "caller terminal");
    const auto pty_start = time_ns();
    for (unsigned i = 0; i < samples; ++i) {
        const auto child = fork();
        if (!child) {
            execl("/usr/bin/sudo", "sudo", "-n", "/usr/bin/account-probe", "pty", "immutable",
                  (char*)nullptr);
            _exit(1);
        }
        wait_for(child, 42);
    }
    const auto pty_elapsed = time_ns() - pty_start;
    verify(tcgetpgrp(0) == getpgrp() && !tcgetattr(0, &after) && before.c_lflag == after.c_lflag &&
               before.c_iflag == after.c_iflag && before.c_oflag == after.c_oflag &&
               before.c_cflag == after.c_cflag &&
               !memcmp(before.c_cc, after.c_cc, sizeof(before.c_cc)),
           "caller terminal restored");
    dprintf(1,
            "account probe passed, %u cached launches each, direct mean %llu us, "
            "sudo CLI with PTY mean %llu us\n",
            samples, elapsed / (samples * 1000), pty_elapsed / (samples * 1000));
}

tunix_service_endpoint provider() {
    tunix_service_endpoint endpoint{};
    const auto scope = call(TU_LOGIN_USERS);
    if (scope >= 0) {
        if (tunix_service_query(int(scope), &endpoint))
            endpoint = {};
        close(int(scope));
    }
    return endpoint;
}

void revoke_during_approval(bool restart) {
    Request request;
    publish(request);
    const auto service = provider();
    verify(service.pid > 1 && service.instance, "current account provider");
    const auto child = fork();
    if (!child) {
        // Use the ordinary tools, not an imitation of the writer's protocol.
        // Redirect input so the edit does not change our terminal generation.
        const int null = open("/dev/null", O_RDONLY);
        verify(null >= 0 && !dup2(null, 0), "redirect account editor");
        if (restart) {
            char pid[16];
            snprintf(pid, sizeof(pid), "%d", service.pid);
            execl("/usr/bin/sudo", "sudo", "-n", "/bin/sh", "-c", "kill -9 \"$1\"", "sh", pid,
                  (char*)nullptr);
        } else {
            execl("/usr/bin/sudo", "sudo", "-n", "useradd", "-m", "-s", "/bin/sh", "other",
                  (char*)nullptr);
        }
        _exit(1);
    }
    wait_for(child, 0);
    if (restart) {
        const auto deadline = time_ns() + 8000000000ull;
        for (;;) {
            const auto current = provider();
            if (current.instance && current.instance != service.instance)
                break;
            verify(time_ns() < deadline, "provider replacement");
            usleep(10000);
        }
    }
    verify(call(TU_LOGIN_EXEC) == -ESTALE && call(TU_LOGIN_EXEC) == -EPERM,
           "stale account authority");
    puts("pending approval revoked");
}
}

extern "C" int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "pty")) {
        verify(getpgrp() == getpid() && tcgetpgrp(0) == getpid() && tcgetsid(0) == getppid(),
               "command owns a fresh foreground group below the monitor");
        target(argv[2]);
    }
    if (argc == 2 && !strcmp(argv[1], "aliases")) {
        library_aliases();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "groups")) {
        const int count = getgroups(0, nullptr);
        verify(count == TUNIX_USER_GROUPS + 1, "credential vector length");
        gid_t groups[TUNIX_USER_GROUPS + 1];
        verify(getgroups(count, groups) == count, "complete credential vector");
        unsigned primary = 0;
        for (auto group : groups) {
            verify(group != 0, "root group survived switch");
            primary += group == getgid();
        }
        verify(primary == 1 && getuid() && getuid() == geteuid(), "switched account IDs");
        puts("extended groups passed");
        return 0;
    }
    if (argc == 2 && (!strcmp(argv[1], "edit") || !strcmp(argv[1], "restart"))) {
        revoke_during_approval(!strcmp(argv[1], "restart"));
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "unrelated")) {
        verify(getuid() == 1000 && call(TU_LOGIN_EXEC) == -EPERM, "approval crossed ordinary exec");
        return 0;
    }
    if (argc == 2)
        target(argv[1]);
    exercise();
    return 0;
}

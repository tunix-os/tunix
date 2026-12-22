// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/service.h>
#include <tunix/terminal_service.h>
#include <tunix/terminal_direct.h>
#include <poll.h>
#include <pty.h>
#include <fcntl.h>
#include <stdlib.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool value, const char* text) {
    if (value)
        return;
    constexpr char prefix[] = "terminal-srv: FAILED ";
    write(2, prefix, sizeof(prefix) - 1);
    write(2, text, strlen(text));
    write(2, "\n", 1);
    _exit(96);
}

void collect(pid_t child, int code = 0) {
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == code,
          "child result");
}
}

extern "C" void terminal_service_tests(pid_t* service) {
    check(tunix_service_start(TU_ROLE_TERMINAL) == -1 && errno == EAGAIN, "singleton admission");
    auto child = fork();
    check(child >= 0, "unsigned fork");
    if (!child) {
        check(tunix_terminal_service(TU_TERMINAL_BIND, nullptr) == -1 && errno == EPERM,
              "ordinary bind refused");
        tunix_terminal_message message{};
        message.argument = SIGINT;
        check(tunix_terminal_service(TU_TERMINAL_SIGNAL, &message) == -1 && errno == EPERM,
              "ordinary signal authority refused");
        char name[] = "/sbin/terminal-srv", entry[] = "--service-bootstrap";
        char* arguments[]{name, entry, nullptr};
        execve(name, arguments, nullptr);
        _exit(97);
    }
    collect(child, 77); // Executing the signed pathname does not acquire its role.

    int old_master, old_slave;
    check(!openpty(&old_master, &old_slave, nullptr, nullptr, nullptr), "PTY before provider loss");
    // Keep multiple status slabs occupied across provider death and replacement.
    int retired_masters[270];
    for (auto& fd : retired_masters) {
        fd = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
        check(fd >= 0, "populate PTY slabs before provider loss");
    }
    int started[2];
    check(!pipe(started), "blocked reader pipe");
    const auto reader = fork();
    check(reader >= 0, "blocked reader fork");
    if (!reader) {
        check(setsid() == getpid() && !ioctl(0, TU_TIOCSCTTY, 0), "death-test controlling session");
        constexpr char active[] = "terminal-srv: active direct client before retirement\n";
        check(write(1, active, sizeof(active) - 1) == sizeof(active) - 1,
              "death-test direct write");
        tunix_terminal_message enrollment{};
        enrollment.argument = 1;
        check(!tunix_terminal_service(TU_TERMINAL_ENROLL, &enrollment), "death-test enrollment");
        auto* control = reinterpret_cast<const tunix_terminal_control_page*>(enrollment.token);
        char byte = 'r';
        if (write(started[1], &byte, 1) != 1)
            _exit(98);
        const bool failed = read(0, &byte, 1) == -1 && errno == EIO;
        _exit(failed && !control->open ? 0 : 98);
    }
    char ready;
    check(read(started[0], &ready, 1) == 1, "blocked reader ready");
    timespec settle{0, 10000000};
    nanosleep(&settle, nullptr);
    check(!kill(*service, SIGKILL), "kill service");
    int status;
    check(waitpid(*service, &status, 0) == *service && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL,
          "service retirement");
    check(tunix_terminal_service(TU_TERMINAL_STATUS, nullptr) == 0, "retired binding closed");
    collect(reader);
    close(started[0]);
    close(started[1]);
    child = fork();
    check(child >= 0, "closed client fork");
    if (!child) {
        char byte;
        pollfd descriptor{0, POLLIN, 0};
        // Diagnostic writes are intentionally unavailable to this ordinary
        // child after service loss. Report through exit status, not the terminal.
        if (read(0, &byte, 1) != -1 || errno != EIO || write(1, "x", 1) != -1 || errno != EIO ||
            poll(&descriptor, 1, 0) != 1 || !(descriptor.revents & POLLHUP))
            _exit(98);
        _exit(0);
    }
    collect(child);
    *service = -1;
    for (unsigned attempt = 0; attempt < 500; ++attempt) {
        *service = tunix_service_start(TU_ROLE_TERMINAL);
        if (*service > 0)
            break;
        check(errno == EAGAIN, "restart admission");
        timespec pause{0, 1000000};
        nanosleep(&pause, nullptr);
    }
    check(*service > 0, "restart after reclamation");
    for (unsigned attempt = 0;
         attempt < 500 && !tunix_terminal_service(TU_TERMINAL_STATUS, nullptr); ++attempt) {
        timespec pause{0, 1000000};
        nanosleep(&pause, nullptr);
    }
    check(tunix_terminal_service(TU_TERMINAL_STATUS, nullptr) == 1, "fresh binding readiness");
    char stale;
    check(read(old_master, &stale, 1) == -1 && errno == EIO && read(old_slave, &stale, 1) == 0 &&
              write(old_slave, "x", 1) == -1 && errno == EIO,
          "old PTY never retargets replacement provider");
    int fresh_master, fresh_slave;
    check(!openpty(&fresh_master, &fresh_slave, nullptr, nullptr, nullptr) &&
              write(fresh_slave, "f", 1) == 1 && read(fresh_master, &stale, 1) == 1 && stale == 'f',
          "fresh provider admits an independent status slab");
    for (auto fd : retired_masters) {
        pollfd event{fd, POLLIN, 0};
        check(poll(&event, 1, 0) == 1 && (event.revents & POLLHUP) && read(fd, &stale, 1) == -1 &&
                  errno == EIO,
              "every retained old PTY stays closed across replacement");
        close(fd);
    }
    close(fresh_slave);
    close(fresh_master);
    close(old_master);
    close(old_slave);
    const char passed[] = "userspace: terminal service authority/hangup/restart passed\n";
    write(1, passed, sizeof(passed) - 1);
}
#endif

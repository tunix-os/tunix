// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "handoff.hpp"

#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <tunix/display_inventory.h>
#include <tunix/seat.h>
#include <unistd.h>

namespace {
#if TUNIX_WAYLAND_OUTPUT_TEST >= 2
volatile sig_atomic_t switching;

void switch_output(int) {
    switching = 1;
}
#endif

bool qualify_wayland_output(int scope, unsigned uid = 65534, bool crash = false) {
    constexpr bool managed_seat = TUNIX_WAYLAND_OUTPUT_TEST >= 2;
    char runtime[] = "/tmp/wayland-output-XXXXXX";
    if (scope < 0 || !mkdtemp(runtime) || chown(runtime, uid, uid) ||
        setenv("XDG_RUNTIME_DIR", runtime, 1) || setenv("WAYLAND_DISPLAY", "scene-test", 1)) {
        dprintf(2, "init: Wayland output fixture setup failed, errno=%d\n", errno);
        return false;
    }
    char capture[sizeof(runtime) + sizeof("/capture")];
    snprintf(capture, sizeof(capture), "%s/capture", runtime);

    int channel[2], report[2];
    const int type = managed_seat ? SOCK_SEQPACKET : SOCK_STREAM;
    if (socketpair(AF_UNIX, type | SOCK_CLOEXEC, 0, channel)) {
        dprintf(2, "init: Wayland output control failed, errno=%d\n", errno);
        rmdir(runtime);
        return false;
    }
    if (pipe2(report, O_CLOEXEC | O_NONBLOCK)) {
        close(channel[0]);
        close(channel[1]);
        rmdir(runtime);
        return false;
    }
    auto redirect = [&] {
        if (dup2(report[1], STDOUT_FILENO) != STDOUT_FILENO ||
            dup2(report[1], STDERR_FILENO) != STDERR_FILENO)
            _exit(124);
    };
    auto collect = [&](pid_t process, int& status, auto&& tick) {
        timespec start{};
        clock_gettime(CLOCK_MONOTONIC, &start);
        for (;;) {
            char bytes[512];
            ssize_t count;
            while ((count = read(report[0], bytes, sizeof(bytes))) > 0)
                write(STDOUT_FILENO, bytes, count);
            const auto observed = waitpid(process, &status, WNOHANG);
            if (observed != 0)
                return observed == process;
            tick();
            pollfd notify{report[0], POLLIN, 0};
            poll(&notify, 1, 100);
            timespec now{};
            if (!clock_gettime(CLOCK_MONOTONIC, &now) &&
                now.tv_sec - start.tv_sec >= (TUNIX_WAYLAND_OUTPUT_TEST == 4 ? 240 : 20)) {
                kill(process, SIGKILL);
                waitpid(process, &status, 0);
                return false;
            }
        }
    };
    const auto server = fork();
    if (!server) {
        close(channel[0]);
        redirect();
        if (setgid(uid) || setuid(uid) || fcntl(channel[1], F_SETFD, 0))
            _exit(125);
        char fd[16];
        snprintf(fd, sizeof(fd), "%d", channel[1]);
#if TUNIX_WAYLAND_OUTPUT_TEST == 2 || TUNIX_WAYLAND_OUTPUT_TEST == 4
        const char* program = TUNIX_WAYLAND_OUTPUT_TEST == 4 && !access("/usr/bin/twc-trace", X_OK)
                                  ? "/usr/bin/twc-trace"
                                  : "/usr/bin/twc";
        execl(program, "twc", "--socket", "scene-test", "--gpu", "--managed-seat",
              "--supervisor-fd", fd, nullptr);
#elif TUNIX_WAYLAND_OUTPUT_TEST == 3
        execl("/usr/bin/twc", "twc", "--socket", "scene-test", "--capture", capture,
              "--managed-seat", "--supervisor-fd", fd, nullptr);
#else
        execl("/usr/bin/twc", "twc", "--socket", "scene-test", "--capture", capture,
              "--supervisor-fd", fd, nullptr);
#endif
        _exit(127);
    }
    close(channel[1]);

    tunix::display::policy::Handoff handoff(scope, channel[0]);
    const bool exec_ready = server > 0 && handoff.expect('e');
    bool ready = false;
    if (exec_ready) {
        if (managed_seat) {
            ready = handoff.launch(server);
        } else {
            const int delegated = tunix_delegate_display(scope, server);
            ready = delegated >= 0 &&
                    send(channel[0], &delegated, sizeof(delegated), MSG_NOSIGNAL) ==
                        sizeof(delegated) &&
                    handoff.expect('r');
        }
    }
    if (!ready)
        dprintf(2, "Wayland bootstrap failed pid=%d exec-ready=%d errno=%d\n", server, exec_ready,
                errno);
    bool pass = false;
    bool killed = false;
    if (ready) {
        int crash_ready[2] = {-1, -1};
        const auto client = crash && pipe(crash_ready) ? -1 : fork();
        if (!client) {
            redirect();
            if (setgid(uid) || setuid(uid))
                _exit(125);
            if (crash) {
                close(crash_ready[0]);
                char fd[16];
                snprintf(fd, sizeof(fd), "%d", crash_ready[1]);
                execl("/usr/bin/wayland-scene-test", "wayland-scene-test", "--egl-crash", fd,
                      nullptr);
                _exit(127);
            }
            if (TUNIX_WAYLAND_OUTPUT_TEST == 4) {
                if (!access("/usr/bin/twc-trace", X_OK))
                    setenv("TUNIX_LATENCY_TRACE", "1", 1);
                execl("/usr/bin/wayland-latency", "wayland-latency", nullptr);
                _exit(127);
            }
            execl("/usr/bin/wayland-scene-test", "wayland-scene-test",
                  TUNIX_WAYLAND_OUTPUT_TEST == 2   ? "--egl"
                  : TUNIX_WAYLAND_OUTPUT_TEST == 3 ? "--native-seat"
                                                   : capture,
                  nullptr);
            _exit(127);
        }
        if (crash_ready[0] >= 0) {
            close(crash_ready[1]);
            pollfd notify{crash_ready[0], POLLIN, 0};
            char signal;
            if (client > 0 && poll(&notify, 1, 5000) == 1 &&
                read(crash_ready[0], &signal, 1) == 1 && signal == 'r')
                killed = !kill(server, SIGKILL);
            close(crash_ready[0]);
            if (!killed && client > 0)
                kill(client, SIGKILL);
        }
        int status;
        auto handle_switch = [&] {
#if TUNIX_WAYLAND_OUTPUT_TEST >= 2
            if (switching) {
                switching = 0;
                if (!handoff.toggle()) {
                    dprintf(2, "display-srv: VT switch failed errno=%d\n", errno);
                    kill(client, SIGTERM);
                } else if (!handoff.visible()) {
                    dprintf(1, "Wayland live text VT active uid=%u\n", uid);
                }
            }
#endif
        };
        pass = client > 0 && collect(client, status, handle_switch) && WIFEXITED(status) &&
               !WEXITSTATUS(status);
    }
    handoff.stop_delivery();
    if (server > 0) {
        // A boot qualification failure still needs to return the user to a VT.
        if (!killed && !(ready && managed_seat && handoff.end_session()))
            kill(server, ready ? SIGTERM : SIGKILL);
        int status{};
        const bool retired = collect(server, status, [] {}) &&
                             (killed ? WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL
                                     : WIFEXITED(status) && !WEXITSTATUS(status));
        if (!retired)
            dprintf(2, "init: Wayland compositor status=%x\n", status);
        pass = pass && retired;
    }
    bool restored = handoff.restore_text();
    // After SIGKILL the provider retires the old scanout asynchronously.
    for (unsigned tries = 0; killed && !restored && tries < 100; ++tries) {
        usleep(10000);
        restored = handoff.restore_text();
    }
    if (!restored) {
        dprintf(2, "display-srv: terminal restore failed errno=%d\n", errno);
        pass = false;
    }
    close(channel[0]);
    close(report[0]);
    close(report[1]);
    unlink(capture);
    if (killed) {
        char socket[sizeof(runtime) + sizeof("/scene-test.lock")];
        snprintf(socket, sizeof(socket), "%s/scene-test", runtime);
        unlink(socket);
        snprintf(socket, sizeof(socket), "%s/scene-test.lock", runtime);
        unlink(socket);
    }
    rmdir(runtime);
    unsetenv("XDG_RUNTIME_DIR");
    unsetenv("WAYLAND_DISPLAY");
    if (killed && pass)
        dprintf(1, "Wayland compositor crash disconnected its client and restored the text VT\n");
    else
        dprintf(pass ? 1 : 2, "Wayland output lease %s\n",
                pass ? "released" : "qualification failed");
    return pass;
}
}

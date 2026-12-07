#pragma once

#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <tunix/display_inventory.h>
#include <unistd.h>

namespace {
void qualify_wayland_output(int scope) {
    char runtime[] = "/tmp/wayland-output-XXXXXX";
    constexpr int uid = 65534;
    if (scope < 0 || !mkdtemp(runtime) || chown(runtime, uid, uid) ||
        setenv("XDG_RUNTIME_DIR", runtime, 1) || setenv("WAYLAND_DISPLAY", "scene-test", 1)) {
        dprintf(2, "init: Wayland output fixture setup failed, errno=%d\n", errno);
        return;
    }
    char capture[sizeof(runtime) + sizeof("/capture")];
    snprintf(capture, sizeof(capture), "%s/capture", runtime);

    int channel[2], report[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, channel)) {
        dprintf(2, "init: Wayland output control failed, errno=%d\n", errno);
        rmdir(runtime);
        return;
    }
    if (pipe2(report, O_CLOEXEC | O_NONBLOCK)) {
        close(channel[0]);
        close(channel[1]);
        rmdir(runtime);
        return;
    }
    auto redirect = [&] {
        if (dup2(report[1], STDOUT_FILENO) != STDOUT_FILENO ||
            dup2(report[1], STDERR_FILENO) != STDERR_FILENO)
            _exit(124);
    };
    auto collect = [&](pid_t process, int& status) {
        for (;;) {
            char bytes[512];
            ssize_t count;
            while ((count = read(report[0], bytes, sizeof(bytes))) > 0)
                write(STDOUT_FILENO, bytes, count);
            const auto observed = waitpid(process, &status, WNOHANG);
            if (observed != 0)
                return observed == process;
            pollfd notify{report[0], POLLIN, 0};
            poll(&notify, 1, 100);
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
        execl("/usr/bin/tunix-compositor", "tunix-compositor", "--socket", "scene-test",
              "--capture", capture, "--supervisor-fd", fd, nullptr);
        _exit(127);
    }
    close(channel[1]);

    auto receive = [&](char expected) {
        pollfd readable{channel[0], POLLIN, 0};
        char byte;
        return poll(&readable, 1, 5000) == 1 && read(channel[0], &byte, 1) == 1 && byte == expected;
    };
    const bool exec_ready = server > 0 && receive('e');
    const int delegated = exec_ready ? tunix_delegate_display(scope, server) : -1;
    const bool ready = delegated >= 0 && send(channel[0], &delegated, sizeof(delegated), MSG_NOSIGNAL) ==
                                        sizeof(delegated) && receive('r');
    if (!ready)
        dprintf(2, "init: Wayland bootstrap pid=%d exec-ready=%d scope=%d errno=%d\n",
                server, exec_ready, delegated, errno);
    close(channel[0]);
    bool pass = false;
    if (ready) {
        const auto client = fork();
        if (!client) {
            redirect();
            if (setgid(uid) || setuid(uid))
                _exit(125);
            execl("/usr/bin/wayland-scene-test", "wayland-scene-test", capture, nullptr);
            _exit(127);
        }
        int status;
        pass = client > 0 && collect(client, status) &&
               WIFEXITED(status) && !WEXITSTATUS(status);
    }
    if (server > 0) {
        // A boot qualification failure still needs to return the user to a VT.
        kill(server, ready ? SIGTERM : SIGKILL);
        int status{};
        const bool retired = collect(server, status) && WIFEXITED(status) &&
                             !WEXITSTATUS(status);
        if (!retired)
            dprintf(2, "init: Wayland compositor status=%x\n", status);
        pass = pass && retired;
    }
    close(report[0]);
    close(report[1]);
    unlink(capture);
    rmdir(runtime);
    unsetenv("XDG_RUNTIME_DIR");
    unsetenv("WAYLAND_DISPLAY");
    dprintf(pass ? 1 : 2, "init: Wayland output lease %s\n", pass ? "released" : "qualification failed");
}
}

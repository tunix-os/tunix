// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../control_packet.hpp"
#include <tunix/capability.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
void child_event(int) {}

int supervise(int link, pid_t child) {
    // The command has a foreground group of its own in our new session.
    // The outer relay can report terminal events but never nominates a PID.
    sigset_t blocked{}, empty{};
    sigaddset(&blocked, SIGCHLD);
    struct sigaction action{};
    action.sa_handler = child_event;
    if (sigaction(SIGCHLD, &action, nullptr) || sigprocmask(SIG_BLOCK, &blocked, nullptr))
        return 1;
    for (;;) {
        int status;
        const auto waited = waitpid(child, &status, WNOHANG | WUNTRACED);
        if (waited < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        if (waited == child) {
            if (WIFEXITED(status))
                return WEXITSTATUS(status);
            if (WIFSIGNALED(status))
                return 128 + WTERMSIG(status);
            if (WIFSTOPPED(status) && service::control::send(link, "S", 1) != 1)
                break;
        }
        pollfd event{link, POLLIN, 0};
        if (ppoll(&event, 1, nullptr, &empty) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        char code;
        if (read(link, &code, 1) != 1)
            break;
        switch (code) {
        case 'C':
            kill(-child, SIGCONT);
            break;
        case 'I':
            kill(-child, SIGINT);
            break;
        case 'Q':
            kill(-child, SIGQUIT);
            break;
        case 'Z':
            kill(-child, SIGTSTP);
            break;
        case 'T':
            kill(-child, SIGTERM);
            break;
        default:
            break;
        }
    }
    kill(-child, SIGHUP);
    kill(-child, SIGCONT);
    return 1;
}
}

// Called in a fresh static login image *after* secure account exec. This code
// never changes identity. Its sole executable input is a kernel-pinned ELF.
// Ordinary invocations of login with this argv have only the caller's rights.
int account_pty_main(int, char** argv) {
    char* end = nullptr;
    const long image = strtol(argv[1], &end, 10);
    if (!end || *end || image < 3 || image > INT32_MAX || fcntl(int(image), F_SETFD, FD_CLOEXEC))
        return 1;
    const int link = fcntl(0, F_DUPFD_CLOEXEC, 3);
    struct termios initial{};
    winsize size{};
    int master, slave;
    if (link < 0 || tcgetattr(1, &initial) || ioctl(1, TIOCGWINSZ, &size) ||
        openpty(&master, &slave, nullptr, &initial, &size) || login_tty(slave)) {
        perror("account terminal");
        return 1;
    }
    // Only forward byte/resize authority. The relay must not be able to
    // regrant, lock or derive the target user's slave from the master.
    constexpr uint64_t rights = TU_RIGHT_READ | TU_RIGHT_WRITE | TU_RIGHT_POLL | TU_RIGHT_IOCTL |
                                TU_RIGHT_SETFL | TU_RIGHT_STAT | TU_RIGHT_TRANSFER;
    if (tunix_fd_rights_limit(master, rights) || service::control::send(link, "M", 1, master) != 1)
        return 1;
    close(master);
    char ready;
    if (read(link, &ready, 1) != 1 || ready != 'R')
        return 1;

    // Synchronize foreground publication with exec. The session leader stays
    // outside the command group so the group is not orphaned on Ctrl+Z.
    int gate[2];
    if (pipe2(gate, O_CLOEXEC))
        return 1;
    signal(SIGCHLD, SIG_DFL);
    const pid_t child = fork();
    if (child < 0)
        return 1;
    if (!child) {
        close(gate[1]);
        close(link);
        if (read(gate[0], &ready, 1) != 1)
            _exit(1);
        fexecve(int(image), argv + 2, environ);
        const int error = errno;
        perror(argv[2]);
        _exit(error == ENOENT ? 127 : 126);
    }
    close(int(image));
    close(gate[0]);
    if (setpgid(child, child) || tcsetpgrp(0, child) || write(gate[1], "R", 1) != 1)
        return 1;
    close(gate[1]);
    return supervise(link, child);
}

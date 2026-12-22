// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../services/control_packet.hpp"
#include "pty_buffer.hpp"
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace {
volatile sig_atomic_t signal_seen, resized;

void event(int signal) {
    if (signal == SIGWINCH)
        resized = 1;
    else
        signal_seen = signal;
}

struct OuterTerminal {
    int fd = -1;
    termios original{};
    bool raw = false;

    bool enter() {
        if (raw)
            return true;
        if (tcgetpgrp(fd) != getpgrp() || tcgetattr(fd, &original))
            return false;
        termios settings = original;
        cfmakeraw(&settings);
        raw = !tcsetattr(fd, TCSANOW, &settings);
        return raw;
    }

    void restore() {
        if (raw) {
            while (tcsetattr(fd, TCSANOW, &original) && errno == EINTR) {
            }
            raw = false;
        }
    }

    ~OuterTerminal() {
        restore();
        if (fd >= 0)
            close(fd);
    }
};

bool bridge(int link, int master, const sigset_t& waiting) {
    OuterTerminal outer;
    // Use a private description. O_NONBLOCK must not leak back into the shell.
    outer.fd = open("/dev/tty", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (outer.fd < 0 || fcntl(master, F_SETFL, O_NONBLOCK) || !outer.enter() ||
        service::control::send(link, "R", 1) != 1)
        return false;
    PtyBuffer input, output;
    bool eof = false, done = false, finished = false;
    resized = 1;
    while (!eof && (!done || !output.empty())) {
        if (signal_seen) {
            const int signo = signal_seen;
            signal_seen = 0;
            const char code = signo == SIGINT    ? 'I'
                              : signo == SIGQUIT ? 'Q'
                              : signo == SIGTSTP ? 'Z'
                                                 : 'T';
            if (signo == SIGHUP || service::control::send(link, &code, 1) != 1)
                break;
        }
        if (resized) {
            resized = 0;
            winsize size{};
            if (!ioctl(outer.fd, TIOCGWINSZ, &size))
                ioctl(master, TIOCSWINSZ, &size);
        }
        if (finished && !done && output.empty()) {
            // A background descendant may retain the slave. Drain the accepted
            // tail, then retire the master when the command itself is gone.
            if (!output.fill(master, done))
                return false;
            if (output.empty())
                break;
        }
        pollfd events[] = {
            {outer.fd,
             short((!finished && !done && input.end < sizeof(input.data) ? POLLIN : 0) |
                   (!output.empty() ? POLLOUT : 0)),
             0},
            {done ? -1 : master,
             short((output.end < sizeof(output.data) ? POLLIN : 0) |
                   (!finished && !input.empty() ? POLLOUT : 0)),
             0},
            {finished ? -1 : link, POLLIN, 0}};
        if (ppoll(events, 3, nullptr, &waiting) < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (events[2].revents) {
            char code;
            const auto bytes = read(link, &code, 1);
            if (bytes <= 0)
                finished = true;
            else if (code == 'S') {
                outer.restore();
                // A relay always needs terminal input. Like a background
                // terminal read, stay stopped until fg actually returns the
                // tty to this job. Never consume another job's keystrokes.
                pid_t foreground;
                do {
                    if (kill(getpid(), SIGSTOP))
                        return false;
                    foreground = tcgetpgrp(outer.fd);
                    if (foreground < 0)
                        return false;
                } while (foreground != getpgrp());
                if (!outer.enter() || service::control::send(link, "C", 1) != 1)
                    return false;
                resized = 1;
                continue; // Poll again after the outer terminal handoff.
            }
        }
        if (events[0].revents & (POLLHUP | POLLERR))
            break;
        if ((events[0].revents & POLLIN) && !input.fill(outer.fd, eof))
            return false;
        if ((events[0].revents & POLLOUT) && !output.flush(outer.fd))
            return false;
        if ((events[1].revents & POLLOUT) && !finished && !input.flush(master))
            return false;
        if ((events[1].revents & (POLLIN | POLLHUP | POLLERR)) &&
            output.end < sizeof(output.data) && !output.fill(master, done))
            return false;
    }
    return true;
}
}

// Called by the unprivileged parent. During authentication the child still
// owns the original foreground tty and restores echo before sending the master.
int account_relay(int link, pid_t child) {
    // Block while inspecting flags and moving bytes. ppoll unmasks atomically
    // with entering the wait, so an idle terminal cannot lose a resize or HUP.
    constexpr int signals[] = {SIGWINCH, SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGTSTP};
    sigset_t blocked{}, saved{};
    for (int signo : signals)
        sigaddset(&blocked, signo);
    bool failed = sigprocmask(SIG_BLOCK, &blocked, &saved) < 0;
    auto waiting = saved;
    struct sigaction action{};
    action.sa_handler = event;
    for (int signo : signals) {
        sigdelset(&waiting, signo);
        if (sigaction(signo, &action, nullptr))
            failed = true;
    }
    pollfd incoming{link, POLLIN, 0};
    service::control::Received received;
    char code;
    while (!failed && !signal_seen && ppoll(&incoming, 1, nullptr, &waiting) < 0)
        failed = errno != EINTR;
    if (failed || signal_seen) {
        // Before exec the child may be waiting in the hidden password read.
        // After exec the monitor observes our disconnect at its start gate.
        kill(child, SIGINT);
    } else if (service::control::receive(link, &code, 1, received) == 1 && code == 'M' &&
               received.count == 1) {
        const int master = received.take();
        failed = !bridge(link, master, waiting);
        close(master);
    }
    close(link);
    sigprocmask(SIG_SETMASK, &saved, nullptr);
    int status;
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return 1;
    if (failed)
        return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

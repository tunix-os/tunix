#include <pty.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

namespace {
volatile sig_atomic_t changed = 0, stopped = 0;

void event(int signo) {
    if (signo == SIGWINCH)
        changed = 1;
    else
        stopped = signo;
}

struct Terminal {
    termios settings{};
    int flags[2]{-1, -1};
    bool raw = false;

    ~Terminal() {
        if (raw)
            tcsetattr(0, TCSANOW, &settings);
        for (unsigned i = 0; i < 2; ++i)
            if (flags[i] >= 0)
                fcntl(int(i), F_SETFL, flags[i]);
    }

    bool enter() {
        if (tcgetattr(0, &settings))
            return false;
        auto next = settings;
        cfmakeraw(&next);
        if (tcsetattr(0, TCSANOW, &next))
            return false;
        raw = true;
        for (unsigned i = 0; i < 2; ++i) {
            flags[i] = fcntl(int(i), F_GETFL);
            if (flags[i] < 0 || fcntl(int(i), F_SETFL, flags[i] | O_NONBLOCK))
                return false;
        }
        return true;
    }
};

struct Buffer {
    char data[4096];
    size_t begin = 0, end = 0;

    bool empty() const {
        return begin == end;
    }

    bool fill(int fd, bool& eof) {
        if (begin) {
            memmove(data, data + begin, end - begin);
            end -= begin;
            begin = 0;
        }
        const auto n = read(fd, data + end, sizeof(data) - end);
        if (n > 0)
            end += size_t(n);
        else if (!n || (n < 0 && errno == EIO))
            eof = true;
        else if (errno != EAGAIN && errno != EINTR)
            return false;
        return true;
    }

    bool flush(int fd) {
        const auto n = write(fd, data + begin, end - begin);
        if (n > 0) {
            begin += size_t(n);
            if (empty())
                begin = end = 0;
        } else if (n < 0 && errno != EAGAIN && errno != EINTR)
            return false;
        return true;
    }
};
}

/** Small terminal-emulator byte bridge, useful before a graphical terminal.
 * PTY output is already postprocessed; the physical console runs raw so it
 * cannot echo/edit it a second time. Poll preserves bounded backpressure. */
int ptyrun_main(int argc, char** argv) {
    if (argc > 1 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        puts(
            "usage: ptyrun [program [argument ...]]\nRun a shell or program in an independent pseudo-terminal.");
        return 0;
    }
    Terminal terminal;
    if (!terminal.enter()) {
        perror("ptyrun: terminal");
        return 1;
    }
    winsize size{25, 80, 0, 0};
    ioctl(0, TIOCGWINSZ, &size);
    int master = -1;
    const auto child = forkpty(&master, nullptr, &terminal.settings, &size);
    if (child < 0) {
        perror("ptyrun: forkpty");
        return 1;
    }
    if (!child) {
        // The parent's restoration object must not run in this new session.
        if (argc > 1)
            execvp(argv[1], argv + 1);
        else {
            const char* shell = getenv("SHELL");
            if (!shell || !*shell)
                shell = "/bin/sh";
            char* args[]{const_cast<char*>(shell), nullptr};
            execvp(shell, args);
        }
        perror("ptyrun: exec");
        _exit(127);
    }
    struct sigaction handler{};
    handler.sa_handler = event;
    sigaction(SIGWINCH, &handler, nullptr);
    sigaction(SIGTERM, &handler, nullptr);
    sigaction(SIGHUP, &handler, nullptr);
    sigaction(SIGINT, &handler, nullptr);
    fcntl(master, F_SETFL, O_NONBLOCK);
    Buffer input, output;
    bool input_eof = false, master_eof = false, failed = false;
    while (!stopped && !(master_eof && output.empty())) {
        if (changed) {
            changed = 0;
            if (!ioctl(0, TIOCGWINSZ, &size))
                ioctl(master, TIOCSWINSZ, &size);
        }
        pollfd events[]{{0, short(!input_eof && input.end < sizeof(input.data) ? POLLIN : 0), 0},
                        {master,
                         short((!master_eof && output.end < sizeof(output.data) ? POLLIN : 0) |
                               (!input.empty() ? POLLOUT : 0)),
                         0},
                        {1, short(!output.empty() ? POLLOUT : 0), 0}};
        if (poll(events, 3, -1) < 0) {
            if (errno == EINTR)
                continue;
            failed = true;
            break;
        }
        if (events[2].revents & POLLOUT)
            if (!output.flush(1)) {
                failed = true;
                break;
            }
        if (events[1].revents & POLLOUT)
            if (!input.flush(master)) {
                failed = true;
                break;
            }
        if (events[0].revents & (POLLIN | POLLHUP))
            if (!input.fill(0, input_eof)) {
                failed = true;
                break;
            }
        if (!master_eof && output.end < sizeof(output.data) &&
            (events[1].revents & (POLLIN | POLLHUP | POLLERR)))
            if (!output.fill(master, master_eof)) {
                failed = true;
                break;
            }
        if (input_eof && input.empty())
            break;
        if (events[2].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            failed = true;
            break;
        }
    }
    close(master);
    if (stopped || failed || !master_eof)
        kill(-child, SIGHUP);
    int status;
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return 1;
    if (failed)
        return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

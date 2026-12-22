// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <pty.h>
#include <tunix/pty.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include "thread_internal.hpp"

namespace {
int information(int descriptor, tunix_pty_info& result) {
    if (ioctl(descriptor, TU_PTY_INFO, &result) < 0)
        return -1;
    if (result.version != 1 || result.bytes != sizeof(result) || result.reserved ||
        result.side != TU_PTY_MASTER) {
        errno = ENOTTY;
        return -1;
    }
    return 0;
}
}

extern "C" {
int posix_openpt(int flags) {
    constexpr unsigned allowed = O_ACCMODE | O_NOCTTY | O_NONBLOCK | O_CLOEXEC;
    if ((unsigned(flags) & ~allowed) || (flags & O_ACCMODE) != O_RDWR) {
        errno = EINVAL;
        return -1;
    }
    return open("/dev/ptmx", flags);
}

int grantpt(int descriptor) {
    return ioctl(descriptor, TU_PTY_GRANT, 0);
}

int unlockpt(int descriptor) {
    int unlocked = 0;
    return ioctl(descriptor, TU_PTY_LOCK, &unlocked);
}

int ptsname_r(int descriptor, char* output, size_t bytes) {
    const int saved = errno;
    tunix_pty_info state{};
    int error = 0;
    char name[32];
    if (information(descriptor, state))
        error = errno;
    else {
        const int count = snprintf(name, sizeof(name), "/dev/pts/%u", state.number);
        if (count < 0 || size_t(count) >= sizeof(name))
            error = EOVERFLOW;
        else if (size_t(count) >= bytes)
            error = ERANGE;
        else if (!output)
            error = EINVAL;
        else
            memcpy(output, name, size_t(count) + 1);
    }
    errno = saved;
    return error;
}

char* ptsname(int descriptor) {
    static thread_local char name[32];
    const int error = ptsname_r(descriptor, name, sizeof(name));
    if (!error)
        return name;
    errno = error;
    return nullptr;
}

int openpty(int* master, int* slave, char* name, const struct termios* settings,
            const struct winsize* size) {
    tunix::thread::DeferCancellation defer;
    if (!master || !slave || master == slave) {
        errno = EINVAL;
        return -1;
    }
    int first = posix_openpt(O_RDWR | O_NOCTTY), second = -1;
    if (first < 0)
        return -1;
    char path[32];
    int error = 0;
    if (grantpt(first) || unlockpt(first))
        error = errno;
    else if ((second = ioctl(first, TU_PTY_OPEN_PEER, O_RDWR | O_NOCTTY)) < 0)
        error = errno;
    else if (settings && tcsetattr(second, TCSAFLUSH, settings))
        error = errno;
    else if (size && ioctl(second, TIOCSWINSZ, size))
        error = errno;
    else if (name)
        error = ptsname_r(first, path, sizeof(path));
    if (error) {
        if (second >= 0)
            close(second);
        close(first);
        errno = error;
        return -1;
    }
    if (name)
        strcpy(name, path);
    *master = first;
    *slave = second;
    return 0;
}

int login_tty(int descriptor) {
    if (setsid() < 0 && !(errno == EPERM && getsid(0) == getpid()))
        return -1;
    if (ioctl(descriptor, TIOCSCTTY, 0) < 0)
        return -1;
    for (int target = 0; target < 3; ++target)
        if (dup2(descriptor, target) < 0 || fcntl(target, F_SETFD, 0) < 0)
            return -1;
    if (descriptor > 2)
        close(descriptor);
    return 0;
}

pid_t forkpty(int* master, char* name, const struct termios* settings, const struct winsize* size) {
    tunix::thread::DeferCancellation defer;
    if (!master) {
        errno = EINVAL;
        return -1;
    }
    int first, second;
    if (openpty(&first, &second, name, settings, size))
        return -1;
    const pid_t child = fork();
    if (!child) {
        close(first);
        if (login_tty(second))
            _exit(127);
        return 0;
    }
    const int error = errno;
    close(second);
    if (child < 0)
        close(first);
    else
        *master = first;
    errno = error;
    return child;
}
}

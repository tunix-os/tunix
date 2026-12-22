// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <unistd.h>
#include <stdlib.h>
#include <dirent.h>
#include <string.h>
#include <signal.h>
#include <termios.h>
#include <tunix/terminal_settings.hpp>
#include <tunix/pty.h>
#include <stdio.h>

extern "C" {
speed_t cfgetispeed(const termios* settings) {
    return settings->c_ispeed;
}

speed_t cfgetospeed(const termios* settings) {
    return settings->c_ospeed;
}

int cfsetispeed(termios* settings, speed_t speed) {
    if (!tunix::terminal::valid_speed(speed)) {
        errno = EINVAL;
        return -1;
    }
    settings->c_ispeed = speed ? speed : settings->c_ospeed;
    return 0;
}

int cfsetospeed(termios* settings, speed_t speed) {
    if (!tunix::terminal::valid_speed(speed)) {
        errno = EINVAL;
        return -1;
    }
    settings->c_ospeed = speed;
    return 0;
}

int cfsetspeed(termios* settings, speed_t speed) {
    if (cfsetospeed(settings, speed))
        return -1;
    settings->c_ispeed = speed;
    return 0;
}

void cfmakeraw(termios* settings) {
    settings->c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    settings->c_oflag &= ~OPOST;
    settings->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    settings->c_cflag = (settings->c_cflag & ~(CSIZE | PARENB)) | CS8;
    settings->c_cc[VMIN] = 1;
    settings->c_cc[VTIME] = 0;
}

void bcopy(const void* source, void* destination, size_t bytes) {
    memmove(destination, source, bytes);
}

void bzero(void* destination, size_t bytes) {
    memset(destination, 0, bytes);
}

unsigned sleep(unsigned seconds) {
    const timespec request{seconds, 0};
    timespec remaining{};
    if (!nanosleep(&request, &remaining)) {
        return 0;
    }
    if (errno != EINTR) {
        return seconds;
    }
    return unsigned(remaining.tv_sec) + (remaining.tv_nsec != 0);
}

int usleep(unsigned microseconds) {
    const timespec request{microseconds / 1000000, (microseconds % 1000000) * 1000};
    return nanosleep(&request, nullptr);
}

void abort() {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGABRT);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    raise(SIGABRT);
    // A returning or ignored handler must not make abort return.
    signal(SIGABRT, SIG_DFL);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    raise(SIGABRT);
    _exit(128 + SIGABRT);
}

int ttyname_r(int fd, char* output, size_t bytes) {
    const int saved = errno;
    int error = 0;
    DIR* directory = nullptr;

    struct stat descriptor{};

    if (fstat(fd, &descriptor) || !isatty(fd)) {
        error = errno;
    } else if ([&]() {
                   tunix_pty_info info{};
                   if (ioctl(fd, TU_PTY_INFO, &info) || info.side != TU_PTY_SLAVE)
                       return false;
                   char path[32];
                   const auto count = snprintf(path, sizeof(path), "/dev/pts/%u", info.number);
                   struct stat node{};
                   if (count < 0 || size_t(count) >= sizeof(path))
                       error = EOVERFLOW;
                   else if (stat(path, &node) || node.st_dev != descriptor.st_dev ||
                            node.st_ino != descriptor.st_ino || node.st_rdev != descriptor.st_rdev)
                       error = ENOENT;
                   else if (size_t(count) >= bytes)
                       error = ERANGE;
                   else {
                       memcpy(output, path, size_t(count) + 1);
                       error = 0;
                   }
                   return true;
               }()) {
        // The conventional name is returned only if visible in this namespace.
    } else if (!(directory = opendir("/dev"))) {
        error = errno;
    } else {
        error = ENOENT;
        for (;;) {
            errno = 0;
            auto* entry = readdir(directory);
            if (!entry) {
                if (errno) {
                    error = errno;
                }
                break;
            }
            char path[sizeof(entry->d_name) + 5];
            memcpy(path, "/dev/", 5);
            const size_t length = strlen(entry->d_name) + 1;
            memcpy(path + 5, entry->d_name, length);

            struct stat node{};

            if (!stat(path, &node) && node.st_dev == descriptor.st_dev &&
                node.st_ino == descriptor.st_ino && node.st_rdev == descriptor.st_rdev) {
                error = bytes < length + 5 ? ERANGE : 0;
                if (!error) {
                    memcpy(output, path, length + 5);
                }
                break;
            }
        }
        closedir(directory);
    }
    errno = saved;
    return error;
}

char* ttyname(int fd) {
    static thread_local char name[261];
    const int error = ttyname_r(fd, name, sizeof(name));
    if (error) {
        errno = error;
        return nullptr;
    }
    return name;
}

int getpagesize() {
    return 4096;
}
}

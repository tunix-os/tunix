// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "prompt.hpp"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <initializer_list>

namespace service::users {
volatile sig_atomic_t interrupted;

void interrupt(int signal) {
    interrupted = signal;
}

bool signals() {
    struct sigaction action{};
    action.sa_handler = interrupt;
    sigemptyset(&action.sa_mask);
    for (int signal : {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGTSTP})
        if (sigaction(signal, &action, nullptr))
            return false;
    sigset_t empty{};
    sigemptyset(&empty);
    return !sigprocmask(SIG_SETMASK, &empty, nullptr);
}

/** One bounded conversation response; consume oversized lines completely before
 * returning an error. Echo is restored on EOF, overflow, interruption and I/O
 * failure. Never print the collected bytes or put them in argv/environment. */
bool response(const char* prompt, char* output, size_t capacity, bool secret, int input,
              int output_fd) {
    memset(output, 0, capacity);
    termios saved{};
    if (tcgetattr(input, &saved))
        return false;
    if (secret) {
        auto hidden = saved;
        hidden.c_lflag &= ~(ECHO | ECHONL | ECHOCTL);
        if (tcsetattr(input, TCSAFLUSH, &hidden))
            return false;
    }
    dprintf(output_fd, "%s", prompt);
    size_t length = 0;
    bool overflow = false, finished = false;
    int error = 0;
    while (!interrupted) {
        char bytes[256];
        const auto count = read(input, bytes, sizeof(bytes));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            error = count == 0 ? ENODATA : errno;
            break;
        }
        for (ssize_t i = 0; i < count; ++i) {
            const char byte = bytes[i];
            if (byte == '\n') {
                finished = true;
                break;
            }
            if (!byte || (!secret && (static_cast<unsigned char>(byte) < 32 || byte == 127))) {
                overflow = true;
                continue;
            }
            if (length + 1 < capacity)
                output[length++] = byte;
            else
                overflow = true;
        }
        explicit_bzero(bytes, sizeof(bytes));
        // A canonical short record without NL is the terminal's VEOF delivery.
        if (finished || size_t(count) < sizeof(bytes)) {
            finished = true;
            break;
        }
    }
    if (secret) {
        int result;
        do {
            result = tcsetattr(input, TCSANOW, &saved);
        } while (result && errno == EINTR);
        if (result && !error)
            error = errno;
        dprintf(output_fd, "\n");
    }
    if (interrupted)
        error = EINTR;
    else if (overflow)
        error = E2BIG;
    else if (!finished && !error)
        error = EIO;
    if (error) {
        explicit_bzero(output, capacity);
        errno = error;
        return false;
    }
    return true;
}
}

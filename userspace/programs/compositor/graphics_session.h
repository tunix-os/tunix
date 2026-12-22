// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <errno.h>
#include <stdbool.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <tunix/seat.h>
#include <unistd.h>

static inline int request_session(void) {
    struct tunix_seat_offer offer;
    if (tunix_offer_seat(&offer))
        return -1;
    int channel = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (channel < 0)
        return -1;
    const struct sockaddr_un address = {.sun_family = AF_UNIX,
                                        .sun_path = TUNIX_DISPLAY_CONTROL_PATH};
    if (connect(channel, (const struct sockaddr*)&address, sizeof(address)) ||
        send(channel, &offer, sizeof(offer), MSG_NOSIGNAL) != sizeof(offer)) {
        const int saved = errno;
        close(channel);
        errno = saved;
        return -1;
    }
    return channel;
}

static inline int negotiate(int channel, int* seat, bool announce) {
    int descriptors[2];
    const size_t bytes = seat ? sizeof(descriptors) : sizeof(descriptors[0]);
    /* Announce our post-exec identity, then await the supervisor's grant. */
    if (announce && write(channel, "e", 1) != 1)
        return -1;
    for (size_t at = 0; at < bytes;) {
        const ssize_t count = read(channel, (char*)descriptors + at, bytes - at);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            errno = EPROTO;
            return -1;
        }
        at += count;
    }
    if (descriptors[0] < 0) {
        errno = descriptors[0] == -EBUSY ? EBUSY : EACCES;
        return -1;
    }
    if (seat)
        *seat = descriptors[1];
    return descriptors[0];
}

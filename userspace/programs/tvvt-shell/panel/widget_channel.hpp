// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QSize>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

namespace tunix::widget {

// Private socketpair between a shell instance and *one* widget process.
// Only the shell chooses the image geometry and creates the backing. A
// configure carries a fresh sealed file, never a name in a shared directory.
constexpr int channel = 3;
enum class Op : uint32_t { configure, invalid, frame, consumed, down, up, motion, scroll };

struct Message {
    Op op;
    uint32_t serial;
    int width = 0,
        height =
            0; // Native ARGB pixels on configure, local x/y for input, line/column for invalid.
    double scale = 1.0;
    int detail = 0; // Button, wheel steps or length of JSON following the pixel array.
    int buttons = 0;
};

/// The 32-bit stride is a QImage requirement. Check the complete mapping
/// before casting to off_t, including the read-only-by-convention settings.
inline qsizetype bytes(const Message& m) {
    if (m.width <= 0 || m.width > INT_MAX / 4 || m.height <= 0 || m.detail < 0)
        return 0;
    return qsizetype(m.width) * 4 * m.height + m.detail;
}

inline bool post(int fd, const Message& m, int buffer = -1) {
    iovec vec{const_cast<Message*>(&m), sizeof(m)};
    msghdr packet{};
    packet.msg_iov = &vec;
    packet.msg_iovlen = 1;
    alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
    if (buffer != -1) {
        packet.msg_control = control;
        packet.msg_controllen = sizeof(control);
        auto* c = CMSG_FIRSTHDR(&packet);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &buffer, sizeof(buffer));
    }
    ssize_t sent;
    do {
        sent = sendmsg(fd, &packet, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (sent < 0 && errno == EINTR);
    return sent == sizeof(m);
}
} // namespace tunix::widget

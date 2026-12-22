// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

namespace service::control {
/** Bounded copied control packet, not a data-plane transport. Own every received
 * FD until explicitly taken; malformed/truncated packets must not leak installs.
 * Four matches the kernel SCM_RIGHTS bound. Receive storage stays on the stack. */
struct Received {
    int descriptors[4]{-1, -1, -1, -1};
    unsigned count = 0;
    Received() = default;
    Received(const Received&) = delete;
    Received& operator=(const Received&) = delete;

    ~Received() {
        for (int fd : descriptors)
            if (fd >= 0)
                close(fd);
    }

    int take(unsigned index = 0) {
        if (index >= count)
            return -1;
        const int fd = descriptors[index];
        descriptors[index] = -1;
        return fd;
    }
};

inline ssize_t receive(int fd, void* bytes, size_t size, Received& received) {
    iovec payload{bytes, size};

    union {
        cmsghdr align;
        unsigned char bytes[CMSG_SPACE(4 * sizeof(int))];
    } ancillary{};

    msghdr message{};
    message.msg_iov = &payload;
    message.msg_iovlen = 1;
    message.msg_control = ancillary.bytes;
    message.msg_controllen = sizeof(ancillary);
    const auto result = recvmsg(fd, &message, MSG_DONTWAIT | MSG_TRUNC | MSG_CMSG_CLOEXEC);
    if (result < 0)
        return result;
    bool invalid = message.msg_flags & MSG_CTRUNC;
    for (auto* header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS ||
            header->cmsg_len < CMSG_LEN(0) || (header->cmsg_len - CMSG_LEN(0)) % sizeof(int)) {
            invalid = true;
            continue;
        }
        const unsigned count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (unsigned i = 0; i < count; ++i) {
            int value;
            memcpy(&value, CMSG_DATA(header) + i * sizeof(value), sizeof(value));
            if (received.count < 4)
                received.descriptors[received.count++] = value;
            else {
                close(value);
                invalid = true;
            }
        }
    }
    if (invalid) {
        errno = EPROTO;
        return -1;
    }
    return result;
}

inline ssize_t send(int fd, const void* bytes, size_t size, int descriptor = -1) {
    if (descriptor < 0)
        return ::send(fd, bytes, size, MSG_DONTWAIT | MSG_NOSIGNAL);
    iovec payload{const_cast<void*>(bytes), size};

    union {
        cmsghdr align;
        unsigned char bytes[CMSG_SPACE(sizeof(int))];
    } ancillary{};

    msghdr message{};
    message.msg_iov = &payload;
    message.msg_iovlen = 1;
    message.msg_control = ancillary.bytes;
    message.msg_controllen = sizeof(ancillary);
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(descriptor));
    memcpy(CMSG_DATA(header), &descriptor, sizeof(descriptor));
    return sendmsg(fd, &message, MSG_DONTWAIT | MSG_NOSIGNAL);
}
}

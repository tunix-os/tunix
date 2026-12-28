// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

namespace service::control {
/** Stack storage sized to the receiving protocol's control packet. Own every
 * installed FD until explicitly taken. Reject extras, including any that fit
 * in control-message padding. The socket layer supports larger transfers. */
template <unsigned Capacity> struct Attachments {
    static_assert(Capacity > 0);
    int descriptors[Capacity];
    unsigned count = 0;

    Attachments() {
        for (auto& fd : descriptors)
            fd = -1;
    }

    Attachments(const Attachments&) = delete;
    Attachments& operator=(const Attachments&) = delete;

    ~Attachments() {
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

template <unsigned Capacity>
inline ssize_t receive(int fd, void* bytes, size_t size, Attachments<Capacity>& received) {
    iovec payload{bytes, size};

    union {
        cmsghdr align;
        unsigned char bytes[CMSG_SPACE(sizeof(received.descriptors))];
    } ancillary{};

    msghdr message{};
    message.msg_iov = &payload;
    message.msg_iovlen = 1;
    message.msg_control = ancillary.bytes;
    message.msg_controllen = sizeof(ancillary);
    const auto result = recvmsg(fd, &message, MSG_DONTWAIT | MSG_TRUNC | MSG_CMSG_CLOEXEC);
    if (result < 0)
        return result;
    bool invalid = message.msg_flags & (MSG_TRUNC | MSG_CTRUNC);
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
            if (received.count < Capacity)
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

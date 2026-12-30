// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/ipc.h>
#include <tunix/render.h>
#include <tunix/render_selection.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static _Thread_local uint64_t selected;

uint64_t tunix_render_select(uint64_t provider) {
    uint64_t old = selected;
    selected = provider;
    return old;
}

uint64_t tunix_render_selected(void) {
    return selected;
}

// Cold setup and completion waits use the same progress timeout.
static int wait_record(int fd, short events) {
    struct pollfd p = {fd, events, 0};
    int ready;
    do {
        ready = poll(&p, 1, 5000);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0)
        return 0;
    if (ready && (p.revents & events))
        return 1;
    errno = ready ? EPIPE : ETIMEDOUT;
    return 0;
}

// A SEQPACKET send either enqueues the complete request or consumes no bytes.
// Once it succeeds, an interrupted receive must only retry the receive.
static int send_record(int fd, const struct msghdr* message, size_t bytes) {
    for (;;) {
        // Both callers supply one complete record. Only an import needs
        // ancillary data and the extra msghdr and vector copy-in.
        const ssize_t n = message->msg_controllen
                              ? sendmsg(fd, message, MSG_NOSIGNAL)
                              : send(fd, message->msg_iov->iov_base, bytes, MSG_NOSIGNAL);
        if (n == (ssize_t)bytes)
            return 0;
        if (n < 0 && (errno == EINTR || (errno == EAGAIN && wait_record(fd, POLLOUT))))
            continue;
        if (n >= 0)
            errno = EIO;
        return -1;
    }
}

static ssize_t receive_record(int fd, struct msghdr* message) {
    const size_t capacity = message->msg_controllen;
    for (;;) {
        if (!wait_record(fd, POLLIN))
            return -1;
        message->msg_controllen = capacity;
        const ssize_t n = recvmsg(fd, message, MSG_CMSG_CLOEXEC | MSG_TRUNC);
        if (n >= 0 || (errno != EINTR && errno != EAGAIN))
            return n;
    }
}

static int receive_handshake(int fd, void* data, size_t bytes, size_t* actual) {
    struct iovec payload = {data, bytes};
    struct msghdr message = {.msg_iov = &payload, .msg_iovlen = 1};
    ssize_t result = receive_record(fd, &message);
    if (result < 0)
        return errno;
    if (!result)
        return EPIPE;
    if (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC))
        return EPROTO;
    *actual = (size_t)result;
    return 0;
}

static int identify(int fd, uint64_t provider, struct tunix_render_provider* info) {
    struct tunix_render_opened opened;
    size_t bytes = 0;
    int error = receive_handshake(fd, &opened, sizeof(opened), &bytes);
    if (error)
        return error;
    if (bytes != sizeof(opened) || opened.provider != provider || !opened.context)
        return EPROTO;

    struct tunix_render_request query = {
        .sequence = 1,
        .operation = TU_RENDER_IDENTIFY,
        .arguments.identify = {TU_RENDER_PROVIDER_VERSION, sizeof(*info)}};
    struct iovec payload = {&query, sizeof(query)};
    const struct msghdr message = {.msg_iov = &payload, .msg_iovlen = 1};
    if (send_record(fd, &message, sizeof(query)))
        return errno;
    error = receive_handshake(fd, info, sizeof(*info), &bytes);
    if (error)
        return error;
    if (bytes < sizeof(info->result) || info->result.sequence != query.sequence)
        return EPROTO;
    if (bytes == sizeof(info->result) &&
        (info->result.error == EINVAL || info->result.error == ENOTSUP ||
         info->result.error == EPROTONOSUPPORT))
        return EPROTONOSUPPORT;
    if (bytes != sizeof(*info) || info->result.error || info->result.name ||
        info->version != TU_RENDER_PROVIDER_VERSION || info->size != bytes ||
        info->provider != provider || info->context != opened.context || !info->protocol ||
        !info->revision)
        return EPROTO;
    return 0;
}

int tunix_render_connect(uint64_t exact, uint64_t after, struct tunix_render_provider* result) {
    if (!result || (exact && after)) {
        errno = EINVAL;
        return -1;
    }
    for (;;) {
        char endpoint[sizeof("render.18446744073709551615")] = "render";
        if (exact || after)
            snprintf(endpoint, sizeof(endpoint), "render%c%llu", exact ? '.' : '+',
                     (unsigned long long)(exact ? exact : after));
        int fd = tunix_service_connect(TU_RENDER_SCOPE, endpoint, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0)
            return -1;
        uint64_t provider = 0;
        socklen_t bytes = sizeof(provider);
        int error = 0;
        struct tunix_render_provider info;
        if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_RENDER_PROVIDER, &provider, &bytes))
            error = errno;
        else if (bytes != sizeof(provider) || provider <= after || (exact && provider != exact))
            error = ESTALE;
        else
            error = identify(fd, provider, &info);
        if (!error) {
            *result = info;
            return fd;
        }
        close(fd);
        if (exact || error != EPROTONOSUPPORT) {
            errno = error;
            return -1;
        }
        after = provider;
    }
}

/* All registered backends use the same record framing. Keep the success
 * path to one request and one reply, including when a leaf travels with
 * either record. A short or malformed reply makes the channel unusable. */
int tunix_render_exchange(int fd, const void* packet, size_t size, int input,
                          struct tunix_render_completion* reply, int* output) {
    if (!packet || !reply || size != sizeof(struct tunix_render_request)) {
        errno = EINVAL;
        return -1;
    }
    uint64_t sequence;
    memcpy(&sequence, packet, sizeof(sequence));
    if (!sequence || sequence == UINT64_MAX) {
        errno = EOVERFLOW;
        return -1;
    }

    union {
        struct cmsghdr align;
        unsigned char bytes[CMSG_SPACE(sizeof(int))];
    } ancillary = {0};
    struct iovec payload = {(void*)packet, size};
    struct msghdr message = {.msg_iov = &payload, .msg_iovlen = 1};
    if (input >= 0) {
        message.msg_control = ancillary.bytes;
        message.msg_controllen = sizeof(ancillary);
        struct cmsghdr* header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(input));
        memcpy(CMSG_DATA(header), &input, sizeof(input));
    }
    if (output)
        *output = -1;
    if (send_record(fd, &message, size))
        return -1;
    payload = (struct iovec){reply, sizeof(*reply)};
    message.msg_control = ancillary.bytes;
    message.msg_controllen = sizeof(ancillary);
    const ssize_t n = receive_record(fd, &message);
    if (n < 0)
        return -1;
    int valid = n == sizeof(*reply) && reply->sequence == sequence &&
                !(message.msg_flags & (MSG_TRUNC | MSG_CTRUNC));
    int leaf = -1;
    for (struct cmsghdr* h = CMSG_FIRSTHDR(&message); h; h = CMSG_NXTHDR(&message, h)) {
        if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS ||
            h->cmsg_len < CMSG_LEN(0)) {
            valid = 0;
            continue;
        }
        // Control padding can fit a second FD. Dispose of every installed
        // descriptor even when the record was truncated or out of sequence.
        const size_t bytes = h->cmsg_len - CMSG_LEN(0);
        if (bytes != sizeof(int) || leaf >= 0)
            valid = 0;
        for (size_t i = 0; i < bytes / sizeof(int); ++i) {
            int value;
            memcpy(&value, (unsigned char*)CMSG_DATA(h) + i * sizeof(int), sizeof(value));
            if (leaf < 0)
                leaf = value;
            else
                close(value);
        }
    }
    if (!valid || (leaf >= 0) != (output && !reply->error)) {
        if (leaf >= 0)
            close(leaf);
        errno = n ? EPROTO : EPIPE;
        return -1;
    }
    if (output)
        *output = leaf;
    return 0;
}

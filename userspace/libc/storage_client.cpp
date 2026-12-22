// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/storage_service.h>
#include <tunix/network_service.h>
#include <tunix/login.h>
#include <tunix/internal/account_ids.hpp>
#include <tunix/ipc.h>
#include <sys/socket.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <string.h>
#include "../services/control_packet.hpp"
#include "thread_internal.hpp"

namespace {
uint64_t now() {
    timespec time{};
    return clock_gettime(CLOCK_MONOTONIC, &time)
               ? 0
               : uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

int wait(int fd, short events, uint64_t deadline) {
    for (;;) {
        const auto time = now();
        if (!time || time >= deadline) {
            errno = ETIMEDOUT;
            return -1;
        }
        pollfd item{fd, events, 0};
        const auto result = poll(&item, 1, int((deadline - time + 999999) / 1000000));
        if (result < 0 && errno == EINTR)
            continue;
        if (result > 0 && (item.revents & events))
            return 0;
        errno = result == 0 ? ETIMEDOUT : result < 0 ? errno : ECONNRESET;
        return -1;
    }
}
}

extern "C" int tunix_storage_service_call(int scope, const tunix_storage_service_request* input,
                                          tunix_storage_service_reply* output, int descriptor,
                                          int* result_fd) {
    // An interrupted reply wait cannot undo a submitted storage operation.
    tunix::thread::DeferCancellation defer;
    if (!input || !output || !result_fd) {
        errno = EINVAL;
        return -1;
    }
    *result_fd = -1;
    tunix_service_endpoint provider{};
    if (tunix_service_query(scope, &provider))
        return -1;
    if (provider.uid != tunix::accounts::core::storage || !provider.instance) {
        errno = EPERM;
        return -1;
    }
    const auto deadline = now() + 30000000000ull;
    int fd = tunix_service_connect(scope, "storage", SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return -1;

    struct Close {
        int fd;

        ~Close() {
            close(fd);
        }
    } close{fd};

    tunix_login_peer peer{};
    socklen_t bytes = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_LOGIN_PEER, &peer, &bytes) || bytes != sizeof(peer) ||
        peer.version != TUNIX_LOGIN_VERSION || peer.size != sizeof(peer) ||
        peer.uid != provider.uid || peer.pid != provider.pid || peer.process != provider.instance) {
        errno = EPERM;
        return -1;
    }
    tunix_storage_service_request request = *input;
    request.version = TUNIX_STORAGE_SERVICE_VERSION;
    request.size = sizeof(request);
    request.sequence = 1; // One fresh conversation, never a reconnect/replay cache.

    struct Erase {
        tunix_storage_service_request& r;

        ~Erase() {
            explicit_bzero(r.password, sizeof(r.password));
        }
    } erase{request};

    for (;;) {
        const auto sent = service::control::send(fd, &request, sizeof(request), descriptor);
        if (sent == sizeof(request))
            break;
        if (sent < 0 && (errno == EAGAIN || errno == EINTR) && !wait(fd, POLLOUT, deadline))
            continue;
        if (sent >= 0)
            errno = EPROTO;
        return -1;
    }
    for (;;) {
        service::control::Received received;
        const auto count = service::control::receive(fd, output, sizeof(*output), received);
        if (count < 0 && (errno == EAGAIN || errno == EINTR) && !wait(fd, POLLIN, deadline))
            continue;
        if (count != sizeof(*output) || output->version != TUNIX_STORAGE_SERVICE_VERSION ||
            output->size != sizeof(*output) || output->sequence != 1 || output->error < 0 ||
            output->error > 4095 || output->ready > 1 || output->device != request.device ||
            received.count !=
                (!output->error && request.operation == TU_STORAGE_BROKER_OPEN ? 1u : 0u)) {
            errno = count < 0 ? errno : EPROTO;
            return -1;
        }
        *result_fd = received.take();
        return 0;
    }
}

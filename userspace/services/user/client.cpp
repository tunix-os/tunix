// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "client.hpp"
#include "protocol.hpp"
#include "../control_packet.hpp"
#include <tunix/credential_limits.h>
#include <tunix/ipc.h>
#include <tunix/login.h>
#include <tunix/account_exec.h>
#include <tunix/service.h>
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace service::users {
namespace {
uint64_t now() {
    timespec value{};
    if (clock_gettime(CLOCK_MONOTONIC, &value))
        return 0;
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

int wait(int fd, short events, uint64_t until) {
    for (;;) {
        const uint64_t time = now();
        if (!time || time >= until) {
            errno = ETIMEDOUT;
            return -1;
        }
        const uint64_t remaining = (until - time + 999999) / 1000000;
        pollfd item{fd, events, 0};
        const int result = poll(&item, 1, remaining > INT32_MAX ? INT32_MAX : int(remaining));
        if (result < 0 && errno == EINTR)
            continue;
        if (result > 0 && (item.revents & events))
            return 0;
        errno = result == 0 ? ETIMEDOUT : result < 0 ? errno : ECONNRESET;
        return -1;
    }
}
}

Client::~Client() {
    close();
}

void Client::close() {
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = -1;
}

int Client::connect_login() {
    const long fd = tunix_syscall6(TU_LOGIN_CONTROL, TU_LOGIN_USERS, 0, 0, 0, 0, 0);
    if (fd < 0) {
        errno = int(-fd);
        return -1;
    }
    const int status = connect(int(fd));
    const int error = errno;
    ::close(int(fd));
    errno = error;
    return status;
}

int Client::connect(int scope, unsigned timeout_ms) {
    if (fd_ >= 0) {
        errno = EISCONN;
        return -1;
    }
    tunix_service_endpoint expected{};
    if (tunix_service_query(scope, &expected))
        return -1;
    if (expected.uid != 0 || !expected.instance || !timeout_ms) {
        errno = EPERM;
        return -1;
    }
    const uint64_t until = now() + uint64_t(timeout_ms) * 1000000;
    do {
        fd_ = tunix_service_connect(scope, "users", SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd_ >= 0)
            break;
        if (errno != EAGAIN && errno != EINTR)
            return -1;
        const timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    } while (now() < until);
    if (fd_ < 0) {
        errno = ETIMEDOUT;
        return -1;
    }
    tunix_login_peer peer{};
    socklen_t size = sizeof(peer);
    if (getsockopt(fd_, SOL_SOCKET, TUNIX_SO_LOGIN_PEER, &peer, &size) || size != sizeof(peer) ||
        peer.version != TUNIX_LOGIN_VERSION || peer.size != sizeof(peer) || peer.uid ||
        peer.pid != expected.pid || peer.process != expected.instance) {
        close();
        errno = EPERM;
        return -1;
    }
    next_ = 1;
    return 0;
}

int Client::call(tunix_user_request& request, tunix_user_reply& reply, unsigned timeout_ms,
                 int requester_proof, int* groups_descriptor) {
    if (groups_descriptor)
        *groups_descriptor = -1;
    if (fd_ < 0 || !next_ || !timeout_ms) {
        errno = fd_ < 0 ? ENOTCONN : EOVERFLOW;
        return -1;
    }
    request.version = TUNIX_USER_VERSION;
    request.size = sizeof(request);
    request.sequence = next_++;
    const uint64_t until = now() + uint64_t(timeout_ms) * 1000000;
    for (;;) {
        const auto sent = control::send(fd_, &request, sizeof(request), requester_proof);
        if (sent == sizeof(request))
            break;
        if (sent < 0 && (errno == EAGAIN || errno == EINTR)) {
            if (!wait(fd_, POLLOUT, until))
                continue;
        }
        const int error = errno ? errno : EIO;
        close();
        errno = error;
        return -1;
    }
    for (;;) {
        control::Received received;
        const auto bytes = control::receive(fd_, &reply, sizeof(reply), received);
        const bool extended = bytes == sizeof(reply) && reply.group_count > TUNIX_USER_GROUPS;
        if (bytes == sizeof(reply) && reply.version == TUNIX_USER_VERSION &&
            reply.size == sizeof(reply) && reply.sequence == request.sequence && reply.error >= 0 &&
            reply.error <= 4095 && reply.password_change_required <= 1 &&
            reply.group_count <= TU_NGROUPS_MAX &&
            (extended ? (!reply.error && groups_descriptor &&
                         (request.flags & TU_USER_EXTENDED_GROUPS) && received.count == 1)
                      : received.count == 0) &&
            canonical(reply.name, sizeof(reply.name)) &&
            canonical(reply.home, sizeof(reply.home)) &&
            canonical(reply.shell, sizeof(reply.shell)) &&
            canonical(reply.session_record.name, sizeof(reply.session_record.name)) &&
            canonical(reply.session_record.terminal_name,
                      sizeof(reply.session_record.terminal_name))) {
            bool padding = false;
            for (auto byte : reply.reserved)
                padding |= byte != 0;
            for (auto byte : reply.session_record.reserved)
                padding |= byte != 0;
            if (!padding && extended) {
                const int fd = received.descriptors[0];
                const auto size =
                    (uint64_t(reply.group_count) * sizeof(uint32_t) + 4095) & ~4095ull;
                struct stat st{};
                padding = tunix_shm_get_seals(fd) != (TU_SHM_SEAL_WRITE | TU_SHM_SEAL_SEAL) ||
                          fstat(fd, &st) || st.st_size < 0 || uint64_t(st.st_size) != size;
                for (auto gid : reply.groups)
                    padding |= gid != 0;
                if (!padding)
                    *groups_descriptor = received.take();
            }
            if (!padding)
                return 0;
        }
        if (bytes < 0 && (errno == EAGAIN || errno == EINTR)) {
            if (!wait(fd_, POLLIN, until))
                continue;
        }
        const int error = bytes >= 0 ? EPROTO : errno;
        close();
        errno = error;
        return -1;
    }
}
}

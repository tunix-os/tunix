// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "handoff.hpp"
#include "unlock.hpp"
#include "../../control_runtime.hpp"
#include <fcntl.h>
#include <limits.h>
#include <tunix/greeter.h>
#include <tunix/display_desktop.h>
#include <sys/wait.h>
#include <grp.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/un.h>

namespace tunix::display::policy {
namespace {
int switch_writer = -1;

int64_t now_ms() {
    timespec now{};
    return clock_gettime(CLOCK_MONOTONIC, &now)
               ? -1
               : int64_t(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

// The kernel limits socket and descriptor memory. Expire idle handshakes so
// that a client that never sends a ticket cannot reserve policy FDs forever.
struct Pending {
    Pending* next;
    int fd;
    int64_t expires;
    tunix_greeter_endpoint hello;
};

void notify_switch(int) {
    const int saved = errno;
    char event = 1;
    write(switch_writer, &event, 1);
    errno = saved;
}

// The listener is in root-owned /run. Admission still requires the kernel's
// connecting process snapshot and redemption against its current foreground VT.
int open_listener() {
    const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -1;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, TUNIX_DISPLAY_CONTROL_PATH);
    if ((unlink(address.sun_path) && errno != ENOENT) ||
        bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ||
        chmod(address.sun_path, 0666) || listen(fd, INT_MAX)) {
        close(fd);
        return -1;
    }
    return fd;
}

// PID 1 connects before passing its private endpoint into the login worker.
bool init_peer(int fd) {
    ucred peer{};
    socklen_t size = sizeof(peer);
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) && size == sizeof(peer) &&
           peer.pid == 1 && peer.uid == 0;
}

void refuse(int channel, int error) {
    const int result[]{-error, -1};
    send(channel, result, sizeof(result), MSG_DONTWAIT | MSG_NOSIGNAL);
}

bool restore(Handoff& handoff) {
    // EOF can precede the driver worker's final fence. Only release input
    // once terminal-srv has acquired the connector and repainted its cells.
    timespec start{};
    if (clock_gettime(CLOCK_MONOTONIC, &start))
        return false;
    for (;;) {
        if (handoff.restore_text())
            return true;
        if (errno != EBUSY && errno != ENODEV && errno != EAGAIN && errno != EINTR)
            return false;
        timespec now{};
        if (clock_gettime(CLOCK_MONOTONIC, &now) || now.tv_sec - start.tv_sec > 5 ||
            (now.tv_sec - start.tv_sec == 5 && now.tv_nsec >= start.tv_nsec))
            return false;
        const timespec interval{0, 10000000};
        nanosleep(&interval, nullptr);
    }
}

bool serve_session(int scope, int channel, const tunix_seat_offer& offer, int switches,
                   int listener) {
    Handoff handoff(scope, channel);
    bool live = handoff.launch(offer.pid);
    // TVVT owns the 15-second dialog and normally restores the old layout
    // itself. The extra five seconds allow for a pending presentation fence.
    // If the compositor wedges, withdraw only this incarnation's fronts.
    int64_t preview = 0;
    int64_t retry = 0;
    while (live) {
        const auto now = now_ms();
        if (now < 0)
            break;
        if (preview && now >= preview)
            break;
        const bool wait = retry > now;
        int64_t until = wait ? retry : INT64_MAX;
        if (preview && preview < until)
            until = preview;
        pollfd events[]{
            {channel, POLLIN, 0}, {switches, POLLIN, 0}, {wait ? -1 : listener, POLLIN, 0}};
        if (poll(events, 3, until == INT64_MAX ? -1 : int(until - now)) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (events[0].revents) {
            tunix_lock_request request{};
            const auto n = recv(channel, &request, sizeof(request), MSG_DONTWAIT | MSG_TRUNC);
            if (n < 0 && (errno == EAGAIN || errno == EINTR))
                continue;
            if (n == 1 && (request.operation == 'b' || request.operation == 'c')) {
                if (request.operation == 'c')
                    preview = 0;
                else if (!preview && handoff.visible())
                    preview = now_ms() + 20000;
                continue;
            }
            if ((n != 1 && n != sizeof(request)) || !tunix_lock_style_valid(&request) ||
                !handoff.visible())
                break;
            preview = 0;
            if (!unlock_login(scope, &handoff, request))
                return false;
            char stale[64];
            while (read(switches, stale, sizeof(stale)) > 0) {
            }
            live = handoff.resume(true);
            continue;
        }
        if (events[2].revents & POLLIN) {
            const int waiting = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (waiting >= 0) {
                refuse(waiting, EBUSY);
                close(waiting);
            } else if (errno == EMFILE || errno == ENFILE || errno == ENOMEM) {
                retry = now_ms() + ::service::control::admission_retry_ns / 1000000;
            }
        }
        if (events[1].revents) {
            char byte;
            if (read(switches, &byte, 1) == 1) {
                live = handoff.toggle();
                if (live)
                    preview = 0;
            }
        }
    }
    handoff.stop_delivery();
    shutdown(channel, SHUT_RDWR);
    if (preview)
        tunix_display_withdraw_desktop(scope, offer.process);
    return restore(handoff);
}

// The greeter gets just the presentation handshake and the private dialog.
// Retain the worker endpoint to acknowledge retirement after the driver fence.
bool serve_greeter(int scope, int worker, int conversation, int switches) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair))
        return true;
    const auto child = launch_greeter(pair[1], conversation);
    close(pair[1]);
    Handoff handoff(scope, pair[0]);
    int status = -1;
    if (child > 0) {
        if (handoff.expect('e') && handoff.launch(child, true)) {
            pollfd events[]{{pair[0], POLLIN, 0}, {switches, POLLIN, 0}};
            while (poll(events, 2, -1) < 0 && errno == EINTR) {
            }
        }
        // Child exit closes its control lane. Shutdown also interrupts an
        // idle dialog when the operator requests the text console.
        shutdown(pair[0], SHUT_RDWR);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
    }
    close(pair[0]);
    handoff.stop_delivery();
    if (!restore(handoff))
        return false;
    if (child > 0 && WIFEXITED(status) && !WEXITSTATUS(status)) {
        const char ack = TU_GREETER_RETIRED;
        send(worker, &ack, 1, MSG_NOSIGNAL);
    }
    return true;
}

}

inline int serve(int scope) {
    int switches[2];
    if (pipe2(switches, O_NONBLOCK | O_CLOEXEC))
        return 1;
    switch_writer = switches[1];
    struct sigaction action{};
    action.sa_handler = notify_switch;
    if (sigaction(SIGUSR1, &action, nullptr))
        return 1;
    const int listener = open_listener();
    if (listener < 0)
        return 1;
    tunix_seat_guard guard{};
    if (!tunix_seat_guard_control(TU_GUARD_INSPECT, &guard)) {
        Handoff recovery(scope, -1);
        recovery.recover_text();
        if (!unlock_login(scope, nullptr) || !restore(recovery))
            return 1;
    } else if (errno != ENOENT) {
        return 1;
    }
    ::service::control::PollArray peers;
    Pending* pending = nullptr;
    int64_t accept_after = 0;
    for (;;) {
        auto now = now_ms();
        if (now < 0)
            return 1;
        int64_t deadline = now < accept_after ? accept_after : INT64_MAX;
        peers.data[0] = {now < accept_after ? -1 : listener, POLLIN, 0};
        peers.data[1] = {switches[0], POLLIN, 0};
        size_t count = 2;
        for (auto* p = pending; p; p = p->next) {
            peers.data[count++] = {p->hello.serial ? -1 : p->fd, POLLIN, 0};
            if (p->expires < deadline)
                deadline = p->expires;
        }
        const int timeout = deadline == INT64_MAX ? -1 : deadline <= now ? 0 : int(deadline - now);
        if (poll(peers.data, count, timeout) < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        now = now_ms();
        if (now < 0)
            return 1;
        if (peers.data[1].revents) {
            char stale[64];
            while (read(switches[0], stale, sizeof(stale)) > 0) {
            }
        }
        size_t i = 2;
        for (auto** link = &pending; auto* p = *link;) {
            const bool ready = peers.data[i++].revents;
            if (!ready && now < p->expires) {
                link = &p->next;
                continue;
            }
            const bool in_time = now < p->expires;
            const int fd = p->fd;
            tunix_seat_offer offer{};
            const auto bytes =
                ready && in_time ? recv(fd, &offer, sizeof(offer), MSG_TRUNC | MSG_DONTWAIT) : -1;
            tunix_greeter_endpoint hello{};
            if (bytes == sizeof(hello))
                memcpy(&hello, &offer, sizeof(hello));
            if (hello.serial &&
                (hello.purpose == TU_GREETER_POLICY || hello.purpose == TU_GREETER_DIALOG) &&
                init_peer(fd)) {
                p->hello = hello;
                Pending** mate = &pending;
                while (*mate &&
                       ((*mate)->hello.serial != hello.serial ||
                        (*mate)->hello.purpose == hello.purpose || (*mate)->expires <= now))
                    mate = &(*mate)->next;
                if (!*mate) {
                    link = &p->next;
                    continue;
                }
                auto* other = *mate;
                *mate = other->next;
                // Removing the mate can invalidate link; unlink p by identity.
                auto** own = &pending;
                while (*own != p)
                    own = &(*own)->next;
                *own = p->next;
                const bool policy = hello.purpose == TU_GREETER_POLICY;
                const bool restored = serve_greeter(scope, policy ? fd : other->fd,
                                                    policy ? other->fd : fd, switches[0]);
                close(other->fd);
                close(fd);
                free(other);
                free(p);
                if (!restored)
                    return 1;
                break;
            }
            *link = p->next;
            free(p);
            if (bytes == sizeof(offer) && !tunix_redeem_seat(fd, &offer)) {
                // This seat has one active login. Reply to other queued
                // conversations before sleeping for the session lifetime.
                while (pending) {
                    auto* other = pending;
                    pending = other->next;
                    refuse(other->fd, EBUSY);
                    close(other->fd);
                    free(other);
                }
                const bool restored = serve_session(scope, fd, offer, switches[0], listener);
                tunix_release_seat(fd, &offer);
                if (!restored) {
                    close(fd);
                    return 1;
                }
                close(fd);
                now = now_ms();
                break;
            } else {
                refuse(fd, EACCES);
            }
            close(fd);
        }
        if (peers.data[0].revents & POLLIN) {
            const int fd = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) {
                if (errno == EMFILE || errno == ENFILE || errno == ENOMEM)
                    accept_after = now + ::service::control::admission_retry_ns / 1000000;
                else if (errno != EINTR && errno != EAGAIN)
                    return 1;
                continue;
            }
            auto* p = static_cast<Pending*>(malloc(sizeof(Pending)));
            if (!p || !peers.reserve(count + 1)) {
                free(p);
                close(fd);
                accept_after = now + ::service::control::admission_retry_ns / 1000000;
                continue;
            }
            *p = {pending, fd, now + 5000, {}};
            pending = p;
        }
    }
}
}

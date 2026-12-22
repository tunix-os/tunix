// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/socket.h>
#include <tunix/display_metadata.h>
#include <tunix/service_peer.h>
#include <unistd.h>

namespace tunix::display::virtio {

/**
 * One control subscription per physical seat. The dispatcher owns the socket
 * and the outstanding revision. Queue owners can only mark the topology dirty,
 * under the same mutex that serializes IRQ rearm. A single pipe byte bridges
 * the race where a presenter consumes an IRQ before poll sees the pending bit.
 */
class TopologyWatch {
    int event_[2]{-1, -1};
    int fd_ = -1;
    bool dirty_ = false;
    uint64_t published_ = 0;
    uint64_t consumed_ = 0;
    tunix_service_peer owner_{};

public:
    bool initialize() {
        return !pipe2(event_, O_CLOEXEC | O_NONBLOCK);
    }

    int socket() const {
        return fd_;
    }

    int changes() const {
        return fd_ >= 0 && !published_ ? event_[0] : -1;
    }

    bool owns(const tunix_service_peer& peer) const {
        return fd_ >= 0 && owner_.incarnation == peer.incarnation && owner_.image == peer.image;
    }

    bool subscribe(int fd, const tunix_service_peer& peer, uint64_t revision) {
        if (fd_ >= 0 || !revision || !mark())
            return false;
        owner_ = peer;
        fd_ = fd;
        // Send an initial snapshot even when the revision is unchanged.
        // The compositor may be restoring a seat that changed while parked.
        consumed_ = 0;
        return true;
    }

    void drop() {
        if (fd_ >= 0)
            close(fd_);
        fd_ = -1;
        published_ = 0;
        // A queued event remains valid for the next subscriber, who always
        // requests a fresh hardware snapshot on enrollment.
    }

    bool mark() {
        if (dirty_)
            return true;
        ssize_t n;
        do {
            n = write(event_[1], "d", 1);
        } while (n < 0 && errno == EINTR);
        dirty_ = n == 1;
        return dirty_;
    }

    bool take() {
        char marker;
        ssize_t n;
        do {
            n = read(event_[0], &marker, 1);
        } while (n < 0 && errno == EINTR);
        dirty_ = false;
        return n == 1;
    }

    void acknowledge() {
        tunix_display_notice ack{};
        const auto n = recv(fd_, &ack, sizeof(ack), MSG_TRUNC | MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            return;
        if (n != sizeof(ack) || ack.version != TU_DISPLAY_WATCH_OUTPUTS || ack.error ||
            !published_ || ack.revision != published_) {
            drop();
            return;
        }
        consumed_ = published_;
        published_ = 0;
    }

    void notify(uint64_t revision) {
        if (consumed_ == revision)
            return;
        const tunix_display_notice event{TU_DISPLAY_WATCH_OUTPUTS, 0, revision};
        if (send(fd_, &event, sizeof(event), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(event)) {
            drop();
            return;
        }
        published_ = revision;
    }
};
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/driver/audio_queue.hpp>
#include <tunix/driver/control_packet.hpp>
#include <tunix/capability.h>
#include <tunix/ipc.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

namespace tunix::audio {
inline uint64_t now() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

/** Fixed storage. Only audio-srv creates the mappings. Each connection has
 * independent backing, so an old pointer can never follow a new stream.
 */
class Link {
    void* memory_[2]{};
    size_t length_[2]{};
    static constexpr uint64_t read = TU_RIGHT_MAP_READ | TU_RIGHT_TRANSFER | TU_RIGHT_STAT;
    static constexpr uint64_t write = read | TU_RIGHT_MAP_WRITE;

    int map(int fd, unsigned i, bool writer) {
        auto* p =
            mmap(nullptr, length_[i], PROT_READ | (writer ? PROT_WRITE : 0), MAP_SHARED, fd, 0);
        if (p == MAP_FAILED)
            return errno;
        memory_[i] = p;
        if (madvise(p, length_[i], MADV_DONTFORK))
            return errno;
        // Populate the PTEs here. First-touch faults do not belong in a mixer.
        if (madvise(p, length_[i], writer ? MADV_POPULATE_WRITE : MADV_POPULATE_READ))
            return errno;
        return 0;
    }

public:
    Queue queue;
    int control = -1;
    bool polling{}; ///< Readable control bytes may signal compatibility poll users.
    Link() = default;
    Link(const Link&) = delete;
    Link& operator=(const Link&) = delete;

    ~Link() {
        for (unsigned i = 0; i < 2; ++i)
            if (memory_[i])
                munmap(memory_[i], length_[i]);
        if (control >= 0)
            close(control);
    }

    /** Adopts a pair on the client. For the creator, returns attenuated
     * descriptors for transfer. Attachments owns all FDs through rollback.
     */
    using Files = ::service::control::Attachments<2>;

    int setup(Files& pair, uint32_t frames, uint32_t width, bool producer, bool create) {
        length_[0] = storage(frames, width);
        length_[1] = page;
        if (!length_[0] || (!create && pair.count != 2))
            return EPROTO;
        for (unsigned i = 0; i < 2; ++i) {
            const bool writer = producer == (i == 0);
            int& fd = pair.descriptors[i];
            if (create) {
                fd = tunix_shm_create(length_[i], O_CLOEXEC);
                if (fd < 0 || tunix_shm_add_seals(fd, TU_SHM_SEAL_SEAL))
                    return errno;
                ++pair.count;
            } else {
                uint64_t rights{};
                struct stat info{};
                if (tunix_fd_rights_get(fd, &rights) || rights != (writer ? write : read) ||
                    tunix_shm_get_seals(fd) != TU_SHM_SEAL_SEAL || fstat(fd, &info) ||
                    info.st_size != off_t(length_[i]))
                    return EPROTO;
            }
            if (const auto e = map(fd, i, writer))
                return e;
            if (create && tunix_fd_rights_limit(fd, writer ? read : write))
                return errno;
        }
        queue.bind(memory_[0], memory_[1], producer, frames, width);
        release(queue.own->gain, TU_AUDIO_UNITY);
        return 0;
    }

    /// Park on a previously captured queue observation and peer liveness.
    int wait(uint64_t deadline) {
        if (const auto error = queue.event.arm())
            return error;
        const auto p = queue.event.predicate();
        pollfd peer{control, short(polling ? 0 : POLLIN), 0};
        tunix_event_wait wait{1, sizeof(wait), p.address, p.expected, uintptr_t(&peer), 1,
                              0, deadline,     0,         0};
        const int n = tunix_wait_events(&wait);
        queue.event.disarm();
        if (n < 0)
            return errno;
        if (n) {
            // The final error publication and the control HUP may wake us
            // together. Preserve a definite revoke or device-loss reason.
            if (const int error = queue.scan())
                return error;
            return EPIPE;
        }
        return wait.event_ready ? 0 : ETIMEDOUT;
    }
};

inline int request(Link& link, const tunix_audio_request& message, tunix_audio_reply& reply,
                   int directory = TU_AUDIO_SCOPE) {
    using namespace ::service::control;
    const bool capture = message.operation == TU_AUDIO_OPEN &&
                         message.config.direction == TU_AUDIO_CAPTURE &&
                         message.config.endpoint.id != TU_AUDIO_LOOPBACK;
    const bool inspect = message.operation == TU_AUDIO_NEXT || message.operation == TU_AUDIO_STATS;
    const bool seat = capture || inspect || message.operation >= TU_AUDIO_SET_VOLUME;
    link.control = tunix_service_connect(seat ? TU_AUDIO_SEAT_SCOPE : directory, TU_AUDIO_SERVICE,
                                         O_NONBLOCK | O_CLOEXEC);
    // Confined playback clients can still enumerate outputs. Only retry
    // discovery before sending anything, never a stream or control request.
    if (inspect && link.control < 0 && errno == EPERM)
        link.control =
            tunix_service_connect(TU_AUDIO_SCOPE, TU_AUDIO_SERVICE, O_NONBLOCK | O_CLOEXEC);
    if (link.control < 0)
        return errno;
    const auto n = send(link.control, &message, sizeof(message));
    if (n != sizeof(message))
        return n < 0 ? errno : EIO;

    pollfd p{link.control, POLLIN, 0};
    // Interactive review has a 30 second lifetime at the provider. Neither
    // a signal nor a discarded readiness hint renews the caller's budget.
    const auto deadline = now() + (capture ? 35000000000ull : 5000000000ull);
    int ready;
    do {
        const auto time = now();
        if (time >= deadline)
            return ETIMEDOUT;
        ready = poll(&p, 1, int((deadline - time + 999999) / 1000000));
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0)
        return ready < 0 ? errno : ETIMEDOUT;
    Link::Files pair;
    const auto bytes = receive(link.control, &reply, sizeof(reply), pair);
    if (bytes != sizeof(reply) || reply.version != TU_AUDIO_PROTOCOL)
        return bytes < 0 ? errno : EPROTO;
    if (reply.error)
        return reply.error <= INT32_MAX ? int(reply.error) : EPROTO;
    const bool driver = message.operation == TU_AUDIO_EXPORT;
    if (!driver && message.operation != TU_AUDIO_OPEN)
        return pair.count ? EPROTO : 0;
    const auto& d = reply.device;
    const auto& config = message.config;
    if (d.direction != config.direction || !d.period || d.period > d.capacity ||
        memcmp(&d.format, &config.format, sizeof(d.format)) ||
        (config.capacity && config.capacity != d.capacity) ||
        (config.period && config.period != d.period))
        return EPROTO;
    return link.setup(pair, d.capacity, frame_bytes(d.format),
                      (d.direction == TU_AUDIO_PLAYBACK) != driver, false);
}

inline int reply_with_files(int fd, const tunix_audio_reply& reply, const Link::Files& pair) {
    if (pair.count != 2 || reply.error)
        return ::service::control::send(fd, &reply, sizeof(reply)) == sizeof(reply) ? 0 : EIO;
    iovec payload{const_cast<tunix_audio_reply*>(&reply), sizeof(reply)};
    alignas(cmsghdr) unsigned char data[CMSG_SPACE(2 * sizeof(int))]{};
    msghdr message{};
    message.msg_iov = &payload;
    message.msg_iovlen = 1;
    message.msg_control = data;
    message.msg_controllen = sizeof(data);
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(2 * sizeof(int));
    memcpy(CMSG_DATA(header), pair.descriptors, 2 * sizeof(int));
    return sendmsg(fd, &message, MSG_DONTWAIT | MSG_NOSIGNAL) == sizeof(reply) ? 0 : EIO;
}
} // namespace tunix::audio

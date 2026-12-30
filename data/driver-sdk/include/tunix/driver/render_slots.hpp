// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/capability.h>
#include <tunix/ipc.h>
#include <tunix/render.h>
#include <tunix/render_image.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace tunix::render {
/** Provider-side state for one presentation registration. Access under the
 * render registry lock. The registration watch keeps the control page charged.
 * The backend separately owns the current image and its device receipt. */
class Presentation {
    tunix_render_single registered_{};
    uint64_t consumer_{}, sequence_{};
    tunix_render_slot_status* page_{};
    int watch_ = -1;

public:
    Presentation() = default;
    Presentation(const Presentation&) = delete;
    Presentation& operator=(const Presentation&) = delete;

    ~Presentation() {
        if (page_)
            munmap(page_, getpagesize());
        if (watch_ >= 0)
            close(watch_);
    }

    /** Mint one registration for a single-plane image. Caller owns the returned
     * leaf and must register the borrowed watch on publication. On failure,
     * fd is -1 and any existing registration stays unchanged. */
    int create(int operating, tunix_render_single view, uint64_t& id, int& fd) {
        fd = -1;
        if (watch_ >= 0)
            return EBUSY;
        if (view.image.planes != 1 || view.image.size != sizeof(view))
            return EINVAL;
        view.image.flags = TU_RENDER_PRESENTATION_SLOT;
        fd = ioctl(operating, TU_RENDER_CREATE_IMAGE, &view);
        if (fd < 0)
            return errno;
        if (ioctl(fd, TU_RENDER_DESCRIBE_IMAGE, &view) ||
            (watch_ = ioctl(fd, TU_RENDER_WATCH, nullptr)) < 0) {
            const int error = errno;
            close(fd);
            fd = -1;
            return error;
        }
        id = view.image.allocation;
        registered_ = view;
        return 0;
    }

    int watch() const {
        return watch_;
    }

    /** Resolve a borrowed registration through this exact operating grant.
     * No raw assertion by a client about its allocation number is sufficient. */
    static int identify(int operating, int input, uint64_t& id) {
        struct {
            tunix_render_image_source source;
            tunix_render_single view;
        } query{};

        query.source.fd = input;
        query.view.image.version = TU_RENDER_IMAGE_VERSION;
        query.view.image.size = sizeof(query.view);
        if (ioctl(operating, TU_RENDER_IMPORT_IMAGE, &query))
            return errno;
        if (query.view.image.flags != TU_RENDER_PRESENTATION_SLOT)
            return EINVAL;
        id = query.view.image.allocation;
        return 0;
    }

    /** One consumer for life. A lost connection never transfers its claim
     * to a replacement. Only this consumer receives the mailbox FD. */
    int claim(uint64_t context, int& fd) {
        if (consumer_)
            return EBUSY;
        fd = tunix_shm_create(getpagesize(), O_CLOEXEC);
        if (fd < 0)
            return errno;
        auto p = mmap(nullptr, getpagesize(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED)
            return errno;
        if (tunix_fd_rights_limit(fd, TU_RIGHT_STAT | TU_RIGHT_TRANSFER | TU_RIGHT_MAP_READ |
                                          TU_RIGHT_MAP_WRITE)) {
            const int error = errno;
            munmap(p, getpagesize());
            return error; // Dispatcher closes any failed reply FD.
        }
        page_ = static_cast<tunix_render_slot_status*>(p);
        consumer_ = context;
        __atomic_store_n(&page_->published, sequence_, __ATOMIC_RELEASE);
        return 0;
    }

    /** A release permits replacement of an unpinned frame. Check the
     * PRIVATE hardware completion separately before reusing its storage. */
    int writable(const tunix_render_single& view) const {
        const auto& point = view.image.ready;
        if (registered_.image.ready.context != point.context || sequence_ >= point.sequence)
            return ESTALE;
        if (!tunix_render_same_layout(&registered_, &view))
            return EINVAL;
        return page_ && __atomic_load_n(&page_->released, __ATOMIC_ACQUIRE) == sequence_ ? 0
                                                                                         : EBUSY;
    }

    /** Only after submission. A consumer cannot invent a new GPU point by
     * writing the advisory page. */
    void publish(uint64_t sequence) {
        sequence_ = sequence;
        if (page_)
            __atomic_store_n(&page_->published, sequence_, __ATOMIC_RELEASE);
    }

    bool readable(uint64_t context, uint64_t sequence) const {
        return page_ && consumer_ == context && sequence == sequence_ &&
               __atomic_load_n(&page_->released, __ATOMIC_ACQUIRE) != sequence_;
    }
};
}

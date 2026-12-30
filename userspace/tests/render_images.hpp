// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../services/control_packet.hpp"
#include <tunix/event.h>
#include <tunix/render_image.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <errno.h>
#include <unistd.h>

namespace tunix::test {
// A reusable charge and watch never imply a reusable public identity. Even
// a derived SAMPLE leaf pins the old contents, as does an in-transit file.
inline bool reissue_snapshot(int operating) {
    tunix_render_single view{{TU_RENDER_IMAGE_VERSION,
                              sizeof(view),
                              0,
                              0,
                              0,
                              1,
                              1,
                              TU_RENDER_ARGB8888,
                              1,
                              TU_RENDER_MOD_PRIVATE,
                              4,
                              TU_RENDER_SAMPLE,
                              TU_RENDER_QUEUED_SNAPSHOT,
                              {1, 3}},
                             {0, 4, 4}};
    const int owner = ioctl(operating, TU_RENDER_CREATE_IMAGE, &view);
    if (owner < 0 || ioctl(owner, TU_RENDER_DESCRIBE_IMAGE, &view))
        return false;
    const int watch = ioctl(owner, TU_RENDER_WATCH, nullptr);
    unsigned rights = TU_RENDER_SAMPLE;
    const int derived = ioctl(owner, TU_RENDER_DERIVE, &rights);
    close(owner);
    tunix_render_reissue next{watch, 0, view.image.allocation, 4};
    if (watch < 0 || derived < 0 || ioctl(operating, TU_RENDER_REISSUE_IMAGE, &next) >= 0 ||
        errno != EBUSY)
        return false;

    // Exercise the dispatcher's actual retirement protocol. The queue holds
    // the only remaining leaf, even though no process has a slot for it.
    const int events = tunix_event_set_create(0);
    tunix_ready_event interest{POLLIN | TUNIX_EVENT_ONESHOT, 0, next.allocation};
    tunix_ready_event event{};
    int pair[2];
    if (events < 0 || tunix_event_set_control(events, TUNIX_EVENT_ADD, watch, &interest) ||
        socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) ||
        ::service::control::send(pair[0], "r", 1, derived) != 1)
        return false;
    close(derived);
    if (tunix_event_set_wait(events, &event, 1, 0, nullptr) ||
        ioctl(operating, TU_RENDER_REISSUE_IMAGE, &next) >= 0 || errno != EBUSY)
        return false;
    close(pair[0]);
    close(pair[1]);
    if (tunix_event_set_wait(events, &event, 1, 0, nullptr) != 1 ||
        event.token != next.allocation || !(event.events & POLLHUP) ||
        tunix_event_set_wait(events, &event, 1, 0, nullptr))
        return false;

    const int alias = dup(watch);
    if (alias < 0 || ioctl(operating, TU_RENDER_REISSUE_IMAGE, &next) >= 0 || errno != EBUSY)
        return false;
    close(alias);
    auto invalid = next;
    invalid.sequence = UINT64_MAX;
    if (ioctl(operating, TU_RENDER_REISSUE_IMAGE, &invalid) >= 0 || errno != EINVAL)
        return false;

    auto stale = next;
    const int leaf = ioctl(operating, TU_RENDER_REISSUE_IMAGE, &next);
    interest.token = next.allocation;
    if (leaf < 0 || next.allocation == stale.allocation ||
        tunix_event_set_control(events, TUNIX_EVENT_MODIFY, watch, &interest) ||
        tunix_event_set_wait(events, &event, 1, 0, nullptr) ||
        ioctl(leaf, TU_RENDER_DESCRIBE_IMAGE, &view) || view.image.allocation != next.allocation ||
        view.image.ready.context != 1 || view.image.ready.sequence != next.sequence ||
        view.image.rights != TU_RENDER_SAMPLE)
        return false;
    close(leaf);
    ++stale.sequence;
    const bool ok = tunix_event_set_wait(events, &event, 1, 0, nullptr) == 1 &&
                    event.token == next.allocation && (event.events & POLLHUP) &&
                    ioctl(operating, TU_RENDER_REISSUE_IMAGE, &stale) < 0 && errno == ESTALE &&
                    ioctl(operating, TU_RENDER_REISSUE_IMAGE, &next) < 0 && errno == EINVAL;
    close(events);
    close(watch);
    return ok;
}

/** Run with an active render ledger. No GPU command consumes this metadata. */
inline bool render_images(int operating, uint64_t provider) {
    struct Planar {
        tunix_render_image image;
        tunix_render_plane planes[2];
    };

    Planar description{{TU_RENDER_IMAGE_VERSION,
                        sizeof(Planar),
                        0,
                        0,
                        0,
                        7,
                        5,
                        TU_RENDER_NV12,
                        2,
                        TU_RENDER_MOD_LINEAR,
                        256,
                        TU_RENDER_SAMPLE | TU_RENDER_TARGET,
                        0,
                        {}},
                       {{8, 16, 80}, {88, 12, 36}}};
    // Rejected extents must roll back their tentative charge.
    --description.planes[1].offset;
    if (ioctl(operating, TU_RENDER_CREATE_IMAGE, &description) >= 0 || errno != EINVAL)
        return false;
    ++description.planes[1].offset;
    const int owner = ioctl(operating, TU_RENDER_CREATE_IMAGE, &description);
    if (owner < 0)
        return false;
    unsigned rights = TU_RENDER_SAMPLE;
    const int leaf = ioctl(owner, TU_RENDER_DERIVE, &rights);
    close(owner);
    if (leaf < 0)
        return false;

    tunix_render_allocation legacy{};
    tunix_render_image header{};
    header.version = TU_RENDER_IMAGE_VERSION;
    header.size = sizeof(header);

    struct {
        tunix_render_image_source source;
        Planar data;
    } imported{{leaf, 0}, {}};

    imported.data.image.version = TU_RENDER_IMAGE_VERSION;
    imported.data.image.size = sizeof(Planar);
    const auto& image = imported.data.image;
    const bool ok = ioctl(leaf, TU_RENDER_DESCRIBE, &legacy) < 0 && errno == ENOTSUP &&
                    ioctl(leaf, TU_RENDER_DESCRIBE_IMAGE, &header) < 0 && errno == ENOSPC &&
                    header.size == sizeof(Planar) && header.planes == 2 && header.bytes == 256 &&
                    ioctl(operating, TU_RENDER_IMPORT_IMAGE, &imported) == 0 &&
                    image.provider == provider && image.grant && image.allocation &&
                    image.allocation == header.allocation && image.rights == TU_RENDER_SAMPLE &&
                    !image.flags && !image.ready.sequence &&
                    tunix_render_image_valid(&image, imported.data.planes) &&
                    imported.data.planes[1].offset == description.planes[1].offset;
    close(leaf);
    return ok && reissue_snapshot(operating);
}
}

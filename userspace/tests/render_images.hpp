// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/render_image.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <unistd.h>

namespace tunix::test {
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
    return ok;
}
}

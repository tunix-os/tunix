// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Versioned description of one render allocation. Offsets describe storage
 * within this object. They never disclose an IOVA, physical address or VA.
 * @see @ref render_contract
 */
#pragma once
#include <tunix/render_allocation.h>
#include <tunix/render_sync.h>
#include <tunix/render_provider.h>

/** Operating FD, tunix_render_image plus planes. Returns a new leaf FD. */
#define TU_RENDER_CREATE_IMAGE 0x54554709u
/** Leaf FD. Initialize version and size. ENOSPC returns the complete header
 * including required size when the plane records did not fit. */
#define TU_RENDER_DESCRIBE_IMAGE 0x5455470au
/** Operating FD. Prefix the output buffer with tunix_render_image_source.
 * Fails with ESTALE for another grant, even on the same physical device. */
#define TU_RENDER_IMPORT_IMAGE 0x5455470bu
/** Operating FD, tunix_render_reissue. Reuse the charge and rearm the
 * provider's sole watch for a retired queued snapshot. Returns a fresh
 * sample-only leaf. The provider must also retire the hardware write. */
#define TU_RENDER_REISSUE_IMAGE 0x5455470cu
#define TU_RENDER_IMAGE_VERSION 2u

/** DRM fourcc spelling. On little-endian x86 ARGB8888 is BGRA in memory. */
#define TU_RENDER_ARGB8888 0x34325241u
#define TU_RENDER_XRGB8888 0x34325258u
#define TU_RENDER_ABGR8888 0x34324241u
#define TU_RENDER_XBGR8888 0x34324258u
#define TU_RENDER_RGB565 0x36314752u
#define TU_RENDER_NV12 0x3231564eu
#define TU_RENDER_P010 0x30313050u

#define TU_RENDER_MOD_LINEAR UINT64_C(0)
/** Provider-private storage. The planes describe the logical transfer
 * layout only. No linear mapping or portable tiling scheme is implied. */
#define TU_RENDER_MOD_PRIVATE UINT64_C(0x00ffffffffffffff)

/** A completed, immutable, sample-only export. Only the provider can
 * produce it. Deriving SAMPLE from TARGET never sets this bit. */
#define TU_RENDER_SNAPSHOT 1u
/** An immutable, sample-only image ordered after a queued write. Describing
 * or forwarding the leaf does not wait. The provider must establish successful
 * completion before admitting a sampler, readback or scanout. Private only. */
#define TU_RENDER_QUEUED_SNAPSHOT 2u
/** Presentation registration. Geometry and the initial producing point are
 * immutable. No pixels can be bound, read or scanned out through this FD.
 * Only TU_RENDER_ACQUIRE_SLOT may turn a point into a sampleable leaf. */
#define TU_RENDER_PRESENTATION_SLOT 4u

/** Reissue within one producer context. Geometry, rights and backing are
 * unchanged. All old leaves (including queued transfers) must be gone.
 * EBUSY leaves the watch unchanged. ESTALE rejects an obsolete identity.
 * The provider must disarm the sole watch and serialize reissue against
 * descriptor operations on it. Use the output identity only on success,
 * then rearm the watch for the new allocation's last release. */
struct tunix_render_reissue {
    int32_t watch;
    uint32_t reserved;
    uint64_t allocation; ///< In: retired identity. Out on success: fresh identity.
    uint64_t sequence;   ///< Strictly newer content point on the original timeline.
};

struct tunix_render_image_source {
    int32_t fd;
    uint32_t reserved;
};

struct tunix_render_plane {
    uint64_t offset; ///< First sample in bytes from allocation start.
    uint64_t stride; ///< Distance in bytes between consecutive rows.
    uint64_t bytes;  ///< This plane's extent, including any row and tail padding.
};

/** Followed by exactly `planes` tunix_render_plane records in format order.
 * Size includes all plane records and excludes the optional import prefix.
 * Header-only discovery works on an inert leaf after provider loss. */
struct tunix_render_image {
    uint32_t version, size;
    uint64_t provider, grant, allocation; ///< Kernel assigned. Supply zeros at creation.
    uint32_t width, height, format, planes;
    uint64_t modifier;
    uint64_t bytes; ///< Logical backing extent. Slot backing is charged separately.
    uint32_t rights, flags;
    struct tunix_render_point ready; ///< Snapshot point, initial slot point or zero.
};

/** Convenience buffer for consumers supporting a single plane. */
struct tunix_render_single {
    struct tunix_render_image image;
    struct tunix_render_plane plane;
};

/** Number of color planes specified by the fourcc. Zero means unsupported. */
static inline unsigned tunix_render_planes(uint32_t format) {
    switch (format) {
    case TU_RENDER_ARGB8888:
    case TU_RENDER_XRGB8888:
    case TU_RENDER_ABGR8888:
    case TU_RENDER_XBGR8888:
    case TU_RENDER_RGB565:
        return 1;
    case TU_RENDER_NV12:
    case TU_RENDER_P010:
        return 2;
    default:
        return 0;
    }
}

/** Validate metadata before allocating or reading the variable-length tail. */
static inline int tunix_render_image_header(const struct tunix_render_image* image) {
    if (image->version != TU_RENDER_IMAGE_VERSION || !image->width || !image->height ||
        !image->bytes || !image->planes || image->planes != tunix_render_planes(image->format) ||
        image->size != sizeof(*image) + image->planes * sizeof(struct tunix_render_plane) ||
        (image->modifier != TU_RENDER_MOD_LINEAR && image->modifier != TU_RENDER_MOD_PRIVATE) ||
        !image->rights || (image->rights & ~(TU_RENDER_SAMPLE | TU_RENDER_TARGET)) ||
        (image->flags && image->flags != TU_RENDER_SNAPSHOT &&
         image->flags != TU_RENDER_QUEUED_SNAPSHOT && image->flags != TU_RENDER_PRESENTATION_SLOT))
        return 0;
    /* Reads must pass through the provider's acquire. The particular
     * pixel formats eligible for exchange are negotiated separately. */
    if ((image->flags == TU_RENDER_QUEUED_SNAPSHOT ||
         image->flags == TU_RENDER_PRESENTATION_SLOT) &&
        image->modifier != TU_RENDER_MOD_PRIVATE)
        return 0;
    if (image->flags)
        return image->rights == TU_RENDER_SAMPLE && image->ready.context && image->ready.sequence &&
               image->ready.sequence != UINT64_MAX;
    return !image->ready.context && !image->ready.sequence;
}

/** Check extents, sample alignment and separation, including subsampled
 * chroma for odd dimensions. Only the active bytes of the final row are
 * required. The provider can require additional device-specific padding. */
static inline int tunix_render_image_valid(const struct tunix_render_image* image,
                                           const struct tunix_render_plane* planes) {
    if (!tunix_render_image_header(image))
        return 0;
    unsigned sample = 4;
    if (image->format == TU_RENDER_NV12)
        sample = 1;
    else if (image->format == TU_RENDER_P010 || image->format == TU_RENDER_RGB565)
        sample = 2;
    for (unsigned i = 0; i < image->planes; ++i) {
        const struct tunix_render_plane* p = &planes[i];
        const uint64_t samples = i ? ((uint64_t)image->width + 1) & ~UINT64_C(1) : image->width;
        const uint64_t rows = i ? ((uint64_t)image->height + 1) / 2 : image->height;
        const uint64_t row = samples * sample;
        if (p->offset > image->bytes || p->bytes > image->bytes - p->offset || p->offset % sample ||
            p->stride % sample || p->stride < row || p->bytes < row ||
            rows - 1 > (p->bytes - row) / p->stride)
            return 0;
        for (unsigned j = 0; j < i; ++j)
            if (planes[j].offset < p->offset + p->bytes &&
                p->offset < planes[j].offset + planes[j].bytes)
                return 0;
    }
    return 1;
}

/** Required import/export bit for a packed private image with deferred acquire. */
static inline uint64_t tunix_render_color_layout(uint32_t format) {
    switch (format) {
    case TU_RENDER_ARGB8888:
        return TU_RENDER_BGRA8_ACQUIRE;
    case TU_RENDER_XRGB8888:
        return TU_RENDER_BGRX8_ACQUIRE;
    case TU_RENDER_ABGR8888:
        return TU_RENDER_RGBA8_ACQUIRE;
    case TU_RENDER_XBGR8888:
        return TU_RENDER_RGBX8_ACQUIRE;
    default:
        return 0;
    }
}

/** Select the exchange contract for an immutable color snapshot.
 * A mask bit describes one set of interchangeable layouts. Other plane
 * counts, modifiers or formats require their own negotiated support. */
static inline uint64_t tunix_render_snapshot_layout(const struct tunix_render_single* view) {
    const struct tunix_render_image* image = &view->image;
    if (image->planes != 1 || !image->flags || image->flags == TU_RENDER_PRESENTATION_SLOT ||
        !image->provider || !image->grant || !image->allocation ||
        !tunix_render_image_valid(image, &view->plane))
        return 0;
    if (image->modifier == TU_RENDER_MOD_PRIVATE) {
        if (view->plane.offset || view->plane.stride != (uint64_t)image->width * 4)
            return 0;
        if (image->flags == TU_RENDER_QUEUED_SNAPSHOT)
            return tunix_render_color_layout(image->format);
        return image->format == TU_RENDER_ARGB8888 ? TU_RENDER_BGRA8_V1 : 0;
    }
    // A new storage modifier needs its own opt-in exchange contract.
    if (image->modifier != TU_RENDER_MOD_LINEAR)
        return 0;
    switch (image->format) {
    case TU_RENDER_ARGB8888:
    case TU_RENDER_XRGB8888:
    case TU_RENDER_ABGR8888:
    case TU_RENDER_XBGR8888:
        return TU_RENDER_LINEAR_V2;
    default:
        return 0;
    }
}

/** Compare the complete storage geometry of two validated single-plane views.
 * The image identity and submission point can change between uses of a slot.
 * This comparison does not validate rights, ownership or synchronization. */
static inline int tunix_render_same_layout(const struct tunix_render_single* a,
                                           const struct tunix_render_single* b) {
    return a->image.planes == 1 && b->image.planes == 1 && a->image.width == b->image.width &&
           a->image.height == b->image.height && a->image.format == b->image.format &&
           a->image.modifier == b->image.modifier && a->image.bytes == b->image.bytes &&
           a->plane.offset == b->plane.offset && a->plane.stride == b->plane.stride &&
           a->plane.bytes == b->plane.bytes;
}

/** Layout of each immutable image produced by this registration. The
 * registration itself is never a valid input to snapshot import. */
static inline uint64_t tunix_render_slot_layout(const struct tunix_render_single* view) {
    if (view->image.flags != TU_RENDER_PRESENTATION_SLOT)
        return 0;
    struct tunix_render_single snapshot = *view;
    snapshot.image.flags = TU_RENDER_QUEUED_SNAPSHOT;
    return tunix_render_snapshot_layout(&snapshot);
}

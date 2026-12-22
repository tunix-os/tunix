// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/display_inventory.h>

/** A connected v1 inventory entry may additionally advertise a pitched
 * software session. Older clients still open v1 and receive packed pixels. */
#define TU_DISPLAY_PITCH_AVAILABLE 2u
#define TU_DISPLAY_PITCH_SESSION 3u
/** The output accepts driver-validated custom pixel dimensions. */
#define TU_DISPLAY_CUSTOM_SIZE 4u

/** Successful pitched offers grant linear little-endian XRGB8888 at offset
 * zero. Present releases the drawing source after its last reader retires. */
struct tunix_display_layout_offer {
    struct tunix_display_offer surface;
    uint32_t stride;
    uint32_t reserved;
};

static inline int tunix_display_decode_pitch(const struct tunix_display_layout_offer *offer,
                                             size_t received, unsigned session,
                                             uint32_t width, uint32_t height,
                                             uint32_t *stride) {
    uint64_t row = (uint64_t)width * 4;
    if (!row || row > UINT32_MAX || !height || offer->surface.version != session)
        return 0;
    if (session == TU_DISPLAY_PITCH_SESSION) {
        if (received != sizeof(*offer) || offer->reserved ||
            offer->stride < row || (offer->stride & 3u))
            return 0;
        row = offer->stride;
    } else if (session != 1 || received != sizeof(offer->surface)) {
        return 0;
    }
    if (height > offer->surface.command_offset / row ||
        offer->surface.command_offset > offer->surface.bytes ||
        (offer->surface.command_offset & 4095u))
        return 0;
    *stride = (uint32_t)row;
    return 1;
}

/** A linear session locates the pixels independently of the mapped grant base.
 * Format uses DRM fourcc values. Software clients currently draw XRGB8888. */
#define TU_DISPLAY_LINEAR_AVAILABLE 32u
#define TU_DISPLAY_LINEAR_SESSION 7u
#define TU_DISPLAY_XRGB8888 0x34325258u
struct tunix_display_linear_offer {
    struct tunix_display_layout_offer layout;
    uint32_t format, reserved;
    uint64_t pixel_offset;
};

static inline unsigned tunix_display_software_session(unsigned flags) {
    if (flags & TU_DISPLAY_LINEAR_AVAILABLE) return TU_DISPLAY_LINEAR_SESSION;
    return (flags & TU_DISPLAY_PITCH_AVAILABLE) ? TU_DISPLAY_PITCH_SESSION : 1u;
}

static inline int tunix_display_decode_linear(const struct tunix_display_linear_offer *record,
                                              size_t received, unsigned session,
                                              uint32_t width, uint32_t height,
                                              uint32_t *stride, uint64_t *offset) {
    *offset = 0;
    if (session != TU_DISPLAY_LINEAR_SESSION)
        return tunix_display_decode_pitch(&record->layout, received, session, width, height, stride);
    const struct tunix_display_layout_offer *layout = &record->layout;
    if (received != sizeof(*record) || layout->surface.version != session ||
        record->format != TU_DISPLAY_XRGB8888 || record->reserved || layout->reserved ||
        !width || !height || (uint64_t)width * 4 > layout->stride ||
        (layout->stride & 3u) || (record->pixel_offset & 3u) ||
        layout->surface.command_offset > layout->surface.bytes ||
        (layout->surface.command_offset & 4095u) || record->pixel_offset > layout->surface.command_offset ||
        height > (layout->surface.command_offset - record->pixel_offset) / layout->stride)
        return 0;
    *stride = layout->stride;
    *offset = record->pixel_offset;
    return 1;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../../../../third_party/virgl/virgl_hw.h"
#include "../../../../third_party/virgl/virgl_protocol.h"
#include <errno.h>
#include <stddef.h>
#include <tunix/render_image.h>
#include <tunix/virgl.h>

namespace tunix::display::virtio {
static_assert(sizeof(tunix_virgl_request) == sizeof(tunix_render_request));

/// VirGL wire values. PIPE_* numbers in a newer Mesa are not a storage ABI.
enum VirglTarget : uint32_t {
    buffer,
    line,
    plane,
    volume,
    cube,
    rectangle,
    line_array,
    plane_array,
    cube_array
};

struct Block {
    uint8_t width, height, bytes, depth_stencil;

    constexpr bool compressed() const {
        return width > 1 || height > 1;
    }

    constexpr uint64_t row(unsigned w) const {
        return (1 + (w - 1) / width) * uint64_t(bytes);
    }

    constexpr unsigned rows(unsigned h) const {
        return 1 + (h - 1) / height;
    }
};

inline constexpr Block formats[] = {
#include "../../../../third_party/virgl/formats.inc"
};

constexpr Block block(unsigned format) {
    return format < sizeof(formats) / sizeof(*formats) ? formats[format] : Block{};
}

constexpr unsigned virgl_color_bytes(unsigned format) {
    const auto b = block(format);
    return b.depth_stencil || b.compressed() ? 0 : b.bytes;
}

constexpr unsigned virgl_depth_bytes(unsigned format) {
    const auto b = block(format);
    return b.depth_stencil ? b.bytes : 0;
}

constexpr bool presentable(unsigned format) {
    switch (format) {
    case VIRGL_FORMAT_B8G8R8A8_UNORM:
    case VIRGL_FORMAT_B8G8R8X8_UNORM:
    case VIRGL_FORMAT_R8G8B8A8_UNORM:
    case VIRGL_FORMAT_R8G8B8X8_UNORM:
    case VIRGL_FORMAT_B8G8R8A8_SRGB:
    case VIRGL_FORMAT_B8G8R8X8_SRGB:
    case VIRGL_FORMAT_R8G8B8A8_SRGB:
    case VIRGL_FORMAT_R8G8B8X8_SRGB:
        return true;
    default:
        return false;
    }
}

struct Level {
    unsigned width, height, slices;
};

/// Caller already proved the level belongs to the mip chain.
constexpr Level mip(const tunix_virgl_image& image, unsigned level) {
    auto shrink = [level](unsigned x) { return x >> level ? x >> level : 1u; };
    return {shrink(image.width), shrink(image.height),
            image.target == volume ? shrink(image.depth) : image.layers};
}

constexpr bool supported(const virgl_supported_format_mask& mask, unsigned format) {
    return format < sizeof(mask.bitmask) * 8 && (mask.bitmask[format / 32] & (1u << (format % 32)));
}

// An exact-format copy avoids a shader conversion on opaque windows. Each
// layout is optional and must work as both a render target and a sampler.
struct SnapshotColor {
    uint32_t virgl, image;
};

inline constexpr SnapshotColor snapshot_colors[] = {
    {VIRGL_FORMAT_B8G8R8A8_UNORM, TU_RENDER_ARGB8888},
    {VIRGL_FORMAT_B8G8R8X8_UNORM, TU_RENDER_XRGB8888},
    {VIRGL_FORMAT_R8G8B8A8_UNORM, TU_RENDER_ABGR8888},
    {VIRGL_FORMAT_R8G8B8X8_UNORM, TU_RENDER_XBGR8888}};

inline uint64_t snapshot_layouts(const virgl_caps_v2& caps) {
    uint64_t layouts = TU_RENDER_BGRA8_V1;
    for (auto color : snapshot_colors)
        if (supported(caps.v1.render, color.virgl) && supported(caps.v1.sampler, color.virgl))
            layouts |= tunix_render_color_layout(color.image);
    return layouts;
}

/** Validate before assigning a host ID. Charge the complete mip tree including
 * every layer, face and sample. Device support and transport geometry are
 * independent. A renderable view cannot enlarge its backing allocation. */
inline int validate_image(const tunix_virgl_image& a, const virgl_caps_v2& caps, uint64_t& bytes) {
    const auto b = block(a.format);
    if (!a.width || !a.height || !a.depth || !a.layers || a.flags || a.target > cube_array ||
        a.width > INT32_MAX || a.height > INT32_MAX || a.depth > INT32_MAX ||
        a.layers > INT32_MAX || a.last_level >= 32)
        return EINVAL;

    if (a.target == buffer) {
        constexpr unsigned binds = VIRGL_BIND_VERTEX_BUFFER | VIRGL_BIND_INDEX_BUFFER |
                                   VIRGL_BIND_CONSTANT_BUFFER | VIRGL_BIND_COMMAND_ARGS |
                                   VIRGL_BIND_STREAM_OUTPUT | VIRGL_BIND_SHADER_BUFFER |
                                   VIRGL_BIND_QUERY_BUFFER | VIRGL_BIND_CUSTOM |
                                   VIRGL_BIND_SAMPLER_VIEW | VIRGL_BIND_RENDER_TARGET;
        if ((a.bind & ~binds) || a.height != 1 || a.depth != 1 || a.layers != 1 || a.samples > 1 ||
            a.last_level || !b.bytes ||
            ((a.bind & VIRGL_BIND_CUSTOM) && a.bind != VIRGL_BIND_CUSTOM))
            return EINVAL;
        bytes = a.width;
        return 0;
    }
    const auto edge = a.target == volume                           ? caps.max_texture_3d_size
                      : a.target == cube || a.target == cube_array ? caps.max_texture_cube_size
                                                                   : caps.max_texture_2d_size;
    const auto role = b.depth_stencil ? VIRGL_BIND_DEPTH_STENCIL : VIRGL_BIND_RENDER_TARGET;
    if (!b.bytes || !a.bind || (a.bind & ~(role | VIRGL_BIND_SAMPLER_VIEW | VIRGL_BIND_LINEAR)) ||
        !supported(caps.v1.sampler, a.format) ||
        (a.bind & VIRGL_BIND_RENDER_TARGET && !supported(caps.v1.render, a.format)) ||
        a.width > edge || a.height > edge || a.depth > edge ||
        (a.target != volume && a.depth != 1) ||
        ((a.target == line || a.target == line_array) && a.height != 1) ||
        (a.target == rectangle && a.last_level) ||
        ((a.target == cube || a.target == cube_array) && (a.width != a.height || a.layers % 6)) ||
        (a.target == cube && a.layers != 6) ||
        (a.target < line_array && a.target != cube && a.layers != 1) ||
        (a.target >= line_array && a.layers > caps.v1.max_texture_array_layers) ||
        (a.samples > 1 && (a.samples > caps.v1.max_samples || a.last_level ||
                           (a.target != plane && a.target != plane_array) ||
                           (a.samples & (a.samples - 1)) || b.compressed())) ||
        !((a.width | a.height | a.depth) >> a.last_level))
        return EINVAL;

    bytes = 0;
    for (unsigned level = 0; level <= a.last_level; ++level) {
        const auto size = mip(a, level);
        uint64_t area = b.row(size.width);
        if (__builtin_mul_overflow(area, b.rows(size.height), &area) ||
            __builtin_mul_overflow(area, size.slices, &area) ||
            __builtin_mul_overflow(area, a.samples ? a.samples : 1, &area) ||
            __builtin_add_overflow(bytes, area, &bytes))
            return EOVERFLOW;
    }
    return 0;
}

/** Return the exact byte span of the tile, excluding final-row padding.
 * A compressed edge block may be partial only when reaching the mip edge. */
inline bool validate_box(const tunix_virgl_image& a, const tunix_virgl_box& box, size_t lane,
                         uint32_t& length) {
    if (box.level > a.last_level || a.samples > 1 || box.offset > lane)
        return false;
    const auto size = mip(a, box.level);
    const auto& r = box.rect;
    if (!r.width || !r.height || r.x >= size.width || r.y >= size.height ||
        r.width > size.width - r.x || r.height > size.height - r.y || box.z >= size.slices)
        return false;
    const bool raw = a.target == buffer;
    const auto b = raw ? Block{1, 1, 1, 0} : block(a.format);
    const auto row = b.row(r.width);
    if (r.x % b.width || r.y % b.height || (r.width % b.width && r.x + r.width != size.width) ||
        (r.height % b.height && r.y + r.height != size.height) ||
        (raw ? box.stride != 0 : box.stride < row || box.stride % b.bytes))
        return false;
    const auto bytes = (b.rows(r.height) - 1) * uint64_t(box.stride) + row;
    if (bytes > lane - box.offset || bytes > UINT32_MAX - 4095)
        return false;
    length = bytes;
    return true;
}
}

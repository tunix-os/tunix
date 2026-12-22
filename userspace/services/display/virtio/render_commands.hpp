// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "control.hpp"

namespace tunix::display::virtio {
struct Transfer3D {
    Header header;
    uint32_t x, y, z, width, height, depth;
    uint64_t offset;
    uint32_t resource, level, stride, layer_stride;
};

static_assert(sizeof(Transfer3D) == 72);

struct Context {
    Header header;
    uint32_t length, init;
    char name[64];
};

struct Submit {
    Header header;
    uint32_t size, padding, nop, tail;
};

// Native render requests refer to names local to the submitting context.
// Only the driver supplies host IDs, immutable geometry and authorized access.
struct RenderRectangle {
    uint32_t name, x, y, width, height;
};

struct RenderBlit {
    RenderRectangle source, destination;
};
enum class RenderAccess { sample, render_target };

struct RenderView {
    uint32_t resource, width, height;
    uint32_t format = 1; ///< VirGL B8G8R8A8_UNORM unless an internal format is supplied.
};

struct BlitSubmission {
    Header header;
    uint32_t bytes, padding, opcode, mask, scissor_min, scissor_max;

    struct Image {
        uint32_t handle, level, format, x, y, z, w, h, d;
    };

    Image dst, src;
};

static_assert(sizeof(BlitSubmission) == 120);

inline bool contains(RenderView view, RenderRectangle r) {
    return view.resource && r.width && r.height && r.x < view.width && r.y < view.height &&
           r.width <= view.width - r.x && r.height <= view.height - r.y;
}

/** Translate a private command snapshot. Resolve must retain each authorized
 * allocation through its completion fence. Version one uses BGRA8 at level zero. */
template <class Resolve>
bool encode_blit(const RenderBlit& request, Header header, Resolve resolve, BlitSubmission& out) {
    RenderView src{}, dst{};
    if (!header.context || !request.source.name || !request.destination.name ||
        !resolve(request.source.name, RenderAccess::sample, src) ||
        !resolve(request.destination.name, RenderAccess::render_target, dst) ||
        !contains(src, request.source) || !contains(dst, request.destination) ||
        src.resource == dst.resource)
        return false;
    auto image = [](RenderView v, RenderRectangle r) -> BlitSubmission::Image {
        return {v.resource, 0, v.format, r.x, r.y, 0, r.width, r.height, 1};
    };
    // VirGL BLIT takes 21 dwords after the opcode. Mask RGBA, nearest filter.
    out = {header,
           88,
           0,
           (21u << 16) | 16,
           15,
           0,
           0,
           image(dst, request.destination),
           image(src, request.source)};
    return true;
}
}

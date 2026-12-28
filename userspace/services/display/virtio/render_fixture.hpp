// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "render_commands.hpp"
#include <string.h>

namespace tunix::display::virtio {
/** Trusted fixture. send waits for the matching renderer fence before returning.
 * The driver owns this transfer page exclusively until teardown. */
template <class Sender>
bool exercise_contexts(Sender send, uint64_t& sequence, uint64_t transfer_iova, uint8_t* mapping) {
    auto header = [&](unsigned type, unsigned context) {
        auto h = request(type, ++sequence);
        h.context = context;
        return h;
    };

    struct Texture {
        Header header;
        uint32_t id, target, format, bind, width, height, depth, layers;
        uint32_t last_level, samples, flags, padding;
    };

    constexpr uint32_t texture = 1;
    if (!send(Context{header(gpu_cmd::create_context, 1), 8, 0, "producer"}) ||
        !send(Context{header(gpu_cmd::create_context, 2), 8, 0, "consumer"}) ||
        !send(Texture{header(gpu_cmd::create_3d, 0), texture, 2, 1, 10, 7, 5, 1, 1, 0, 0, 0, 0}))
        return false;
    for (unsigned id = 1; id <= 2; ++id) {
        if (!send(Resource{header(gpu_cmd::attach_resource, id), texture, 0}) ||
            !send(Submit{header(gpu_cmd::submit_3d, id), 4, 0, 0, 0}))
            return false;
    }
    if (!send(Attach{header(gpu_cmd::attach_backing, 0), texture, 1, transfer_iova, 4096, 0}))
        return false;
    // Upload a subrectangle with row padding. Read into a disjoint slice
    // and verify both the texels and untouched destination guard bytes.
    auto* pixels = mapping;
    constexpr unsigned stride = 28, width = 3, height = 2, destination = 128;
    memset(pixels, 0xcd, 4096);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width * 4; ++x)
            pixels[y * stride + x] = 1 + y * width * 4 + x;
    Transfer3D region{header(gpu_cmd::transfer_to_host_3d, 1),
                      1,
                      1,
                      0,
                      width,
                      height,
                      1,
                      0,
                      texture,
                      0,
                      stride,
                      0};
    if (!send(region))
        return false;
    region.header = header(gpu_cmd::transfer_from_host_3d, 2);
    region.offset = destination;
    if (!send(region))
        return false;
    for (unsigned i = 0; i < stride * height; ++i) {
        const unsigned y = i / stride, x = i % stride;
        const unsigned expected = x < width * 4 ? 1 + y * width * 4 + x : 0xcd;
        if (pixels[destination + i] != expected)
            return false;
    }
    // The producer scales one uploaded texel across the shared render target.
    // Its completed fence admits the consumer's sample into the first texture.
    constexpr uint32_t shared = 2;
    if (!send(Texture{header(gpu_cmd::create_3d, 0), shared, 2, 1, 10, 7, 5, 1, 1, 0, 0, 0, 0}) ||
        !send(Resource{header(gpu_cmd::attach_resource, 1), shared, 0}) ||
        !send(Resource{header(gpu_cmd::attach_resource, 2), shared, 0}))
        return false;
    // Both contexts use local names 1 (sample) and 2 (target). The second
    // context resolves those names to the opposite host allocations.
    for (unsigned context = 1; context <= 2; ++context) {
        auto resolve = [&](uint32_t name, RenderAccess access, RenderView& view) {
            if (name != (access == RenderAccess::sample ? 1u : 2u))
                return false;
            view = {(name == context) ? texture : shared, 7, 5};
            return true;
        };
        RenderBlit command = context == 1 ? RenderBlit{{1, 1, 1, 1, 1}, {2, 0, 0, 7, 5}}
                                          : RenderBlit{{1, 0, 0, 7, 5}, {2, 1, 1, width, height}};
        BlitSubmission draw{};
        if (!encode_blit(command, header(gpu_cmd::submit_3d, context), resolve, draw) ||
            !send(draw))
            return false;
    }
    region.header = header(gpu_cmd::transfer_from_host_3d, 2);
    region.offset = 256;
    if (!send(region))
        return false;
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width * 4; ++x)
            if (pixels[region.offset + y * stride + x] != 1 + x % 4)
                return false;
    if (!send(Resource{header(gpu_cmd::detach_resource, 1), shared, 0}) ||
        !send(Resource{header(gpu_cmd::detach_resource, 2), shared, 0}) ||
        !send(Resource{header(gpu_cmd::unref, 0), shared, 0}))
        return false;
    if (!send(Resource{header(gpu_cmd::detach_backing, 0), texture, 0}))
        return false;
    for (unsigned id = 1; id <= 2; ++id)
        if (!send(Resource{header(gpu_cmd::detach_resource, id), texture, 0}) ||
            !send(header(gpu_cmd::destroy_context, id)))
            return false;
    return send(Resource{header(gpu_cmd::unref, 0), texture, 0});
}
}

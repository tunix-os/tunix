#pragma once
#include "control.hpp"
#include <string.h>

namespace tunix::display::virtio {
struct Context { Header header; uint32_t length, init; char name[64]; };
struct Submit { Header header; uint32_t size, padding, nop, tail; };

/** Trusted fixture. send waits for the matching renderer fence before returning.
 * The driver owns this transfer page exclusively until teardown. */
template<class Sender>
bool exercise_contexts(Sender send, uint64_t& sequence, uint64_t transfer_iova,
                       uint8_t* mapping) {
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
    if (!send(Context{header(0x200, 1), 8, 0, "producer"}) ||
        !send(Context{header(0x200, 2), 8, 0, "consumer"}) ||
        !send(Texture{header(0x204, 0), texture, 2, 1, 10, 7, 5, 1, 1, 0, 0, 0, 0}))
        return false;
    for (unsigned id = 1; id <= 2; ++id) {
        if (!send(Resource{header(0x202, id), texture, 0}) ||
            !send(Submit{header(0x207, id), 4, 0, 0, 0}))
            return false;
    }
    struct Transfer3D {
        Header header;
        uint32_t x, y, z, width, height, depth;
        uint64_t offset;
        uint32_t resource, level, stride, layer_stride;
    };
    static_assert(sizeof(Transfer3D) == 72);
    if (!send(Attach{header(0x106, 0), texture, 1, transfer_iova, 4096, 0}))
        return false;
    // Upload a subrectangle with row padding. Read into a disjoint slice
    // and verify both the texels and untouched destination guard bytes.
    auto* pixels = mapping;
    constexpr unsigned stride = 28, width = 3, height = 2, destination = 128;
    memset(pixels, 0xcd, 4096);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width * 4; ++x)
            pixels[y * stride + x] = 1 + y * width * 4 + x;
    Transfer3D region{header(0x205, 1), 1, 1, 0, width, height, 1, 0,
                      texture, 0, stride, 0};
    if (!send(region))
        return false;
    region.header = header(0x206, 2);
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
    if (!send(Texture{header(0x204, 0), shared, 2, 1, 10, 7, 5, 1, 1, 0, 0, 0, 0}) ||
        !send(Resource{header(0x202, 1), shared, 0}) ||
        !send(Resource{header(0x202, 2), shared, 0}))
        return false;
    struct Blit {
        Header header;
        uint32_t bytes, padding, opcode, mask, scissor_min, scissor_max;
        struct Image { uint32_t handle, level, format, x, y, z, w, h, d; };
        Image dst, src;
    };
    // VirGL BLIT takes 21 dwords after the opcode. Mask RGBA, nearest filter.
    constexpr uint32_t blit = (21u << 16) | 16;
    Blit draw{header(0x207, 1), 88, 0, blit, 15, 0, 0,
              {shared, 0, 1, 0, 0, 0, 7, 5, 1},
              {texture, 0, 1, 1, 1, 0, 1, 1, 1}};
    if (!send(draw))
        return false;
    draw.header = header(0x207, 2);
    draw.dst = {texture, 0, 1, 1, 1, 0, width, height, 1};
    draw.src = {shared, 0, 1, 0, 0, 0, 7, 5, 1};
    if (!send(draw))
        return false;
    region.header = header(0x206, 2);
    region.offset = 256;
    if (!send(region))
        return false;
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width * 4; ++x)
            if (pixels[region.offset + y * stride + x] != 1 + x % 4)
                return false;
    if (!send(Resource{header(0x203, 1), shared, 0}) ||
        !send(Resource{header(0x203, 2), shared, 0}) ||
        !send(Resource{header(0x102, 0), shared, 0}))
        return false;
    if (!send(Resource{header(0x107, 0), texture, 0}))
        return false;
    for (unsigned id = 1; id <= 2; ++id)
        if (!send(Resource{header(0x203, id), texture, 0}) || !send(header(0x201, id)))
            return false;
    return send(Resource{header(0x102, 0), texture, 0});
}
}

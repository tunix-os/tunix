// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../../../../data/driver-sdk/include/tunix/driver/display_state.hpp"
#include <stddef.h>
#include <stdint.h>

namespace tunix::display::virtio {
// Virtio GPU controlq, little endian on Tunix's x86-64 target. These IDs
// belong to virtio_gpu_ctrl_type, separate from VirGL commands carried in
// SUBMIT_3D. All devices use the same wire IDs regardless of feature set.
namespace gpu_cmd {
enum : uint32_t {
    get_display_info = 0x0100,
    create_2d = 0x0101,
    unref = 0x0102,
    set_scanout = 0x0103,
    flush = 0x0104,
    transfer_to_host_2d = 0x0105,
    attach_backing = 0x0106,
    detach_backing = 0x0107,
    get_capset_info = 0x0108,
    get_capset = 0x0109,
    get_edid = 0x010a,
    create_blob = 0x010c,
    create_context = 0x0200,
    destroy_context = 0x0201,
    attach_resource = 0x0202,
    detach_resource = 0x0203,
    create_3d = 0x0204,
    transfer_to_host_3d = 0x0205,
    transfer_from_host_3d = 0x0206,
    submit_3d = 0x0207,
    map_blob = 0x0208,
    unmap_blob = 0x0209,
};
}

namespace gpu_reply {
enum : uint32_t {
    ok = 0x1100,
    display_info = 0x1101,
    capset_info = 0x1102,
    capset = 0x1103,
    edid = 0x1104,
    map_info = 0x1106,
    error = 0x1200,
    out_of_memory = 0x1201,
    invalid_parameter = 0x1205,
};
}

struct Header {
    uint32_t type, flags;
    uint64_t fence;
    uint32_t context;
    uint8_t ring, reserved[3];
};

struct Scanout {
    uint32_t x, y, width, height, enabled, flags;
};

struct DisplayInfo {
    Header header;
    Scanout outputs[16]; // Fixed GET_DISPLAY_INFO wire layout, per GPU.
};

static_assert(sizeof(Header) == 24 && offsetof(Header, fence) == 8);
static_assert(sizeof(Scanout) == 24 && sizeof(DisplayInfo) == 408);

inline Header request(uint32_t type, uint64_t fence) {
    return {type, 1, fence, 0, 0, {}};
}

inline bool completed(const Header& header, uint32_t type, uint64_t fence) {
    return header.type == type && header.flags == 1 && header.fence == fence && header.context == 0;
}

inline Header get_display_info(uint64_t fence) {
    return request(gpu_cmd::get_display_info, fence);
}

/// Inspect a private completion snapshot only after the used-ring acquire.
/// Validate the full response before publishing any connector changes.
inline bool valid_display_info(const DisplayInfo& info, size_t written, unsigned advertised,
                               uint64_t fence) {
    if (written != sizeof(info) || !advertised || advertised > 16 ||
        !completed(info.header, gpu_reply::display_info, fence))
        return false;
    for (unsigned i = 0; i < advertised; ++i) {
        const auto& output = info.outputs[i];
        if (output.enabled && (!output.width || !output.height))
            return false;
    }
    return true;
}

struct GetCapsetInfo {
    Header header;
    uint32_t index, padding;
};

struct CapsetInfo {
    Header header;
    uint32_t id, version, bytes, padding;
};

static_assert(sizeof(GetCapsetInfo) == 32 && sizeof(CapsetInfo) == 40);

struct GetEdid {
    Header header;
    uint32_t scanout, padding;
};

struct Edid {
    Header header;
    uint32_t bytes, padding;
    uint8_t data[1024]; // Fixed response payload in the virtio-gpu ABI.
};

static_assert(sizeof(GetEdid) == 32 && sizeof(Edid) == 1056);

inline GetEdid get_edid(unsigned scanout, uint64_t fence) {
    return {request(gpu_cmd::get_edid, fence), scanout, 0};
}

/// QEMU advertises its entire EDID allocation, including unused padding.
/// Publish only complete, checksummed blocks named by the base block.
inline size_t edid_bytes(const Edid& response, size_t written, uint64_t fence) {
    constexpr uint8_t signature[]{0, 255, 255, 255, 255, 255, 255, 0};
    if (!completed(response.header, gpu_reply::edid, fence) || written > sizeof(response) ||
        response.bytes < 128 || response.bytes > sizeof(response.data) ||
        written < offsetof(Edid, data) + response.bytes)
        return 0;
    for (size_t i = 0; i < sizeof(signature); ++i)
        if (response.data[i] != signature[i])
            return 0;
    const size_t bytes = (size_t(response.data[126]) + 1) * 128;
    if (bytes > response.bytes)
        return 0;
    for (size_t block = 0; block < bytes; block += 128) {
        uint8_t sum = 0;
        for (size_t i = 0; i < 128; ++i)
            sum += response.data[block + i];
        if (sum)
            return 0;
    }
    return bytes;
}

struct Create {
    Header header;
    uint32_t resource, format, width, height;
};

struct Resource {
    Header header;
    uint32_t resource, padding;
};

struct Attach {
    Header header;
    uint32_t resource, entries;
    uint64_t iova;
    uint32_t bytes, padding;
};

struct SetScanout {
    Header header;
    Damage rectangle;
    uint32_t scanout, resource;
};

struct Flush {
    Header header;
    Damage rectangle;
    uint32_t resource, padding;
};

static_assert(sizeof(Create) == 40 && sizeof(Resource) == 32);
static_assert(sizeof(Attach) == 48 && offsetof(Attach, iova) == 32);
static_assert(sizeof(SetScanout) == 48 && sizeof(Flush) == 48);

/// The provider supplies one contiguous IOVA extent. Its physical pages need
/// not be contiguous. Describe the pixels only, excluding allocator padding.
inline bool prepare_resource(Mode mode, uint64_t stride, uint64_t available, uint32_t resource,
                             uint64_t iova, uint64_t create_fence, uint64_t attach_fence,
                             Create& create, Attach& attach) {
    if (!resource || !fits(mode, stride, available) || stride != uint64_t(mode.width) * 4 ||
        mode.height > UINT32_MAX / stride)
        return false;
    const auto bytes = uint32_t(stride * mode.height);
    if (iova > UINT64_MAX - (bytes - 1))
        return false;
    // Virtio B8G8R8X8_UNORM stores XRGB8888 as B,G,R,X on little endian.
    create = {request(gpu_cmd::create_2d, create_fence), resource, 2, mode.width, mode.height};
    attach = {request(gpu_cmd::attach_backing, attach_fence), resource, 1, iova, bytes, 0};
    return true;
}

inline SetScanout set_scanout(unsigned scanout, Mode mode, uint32_t resource, uint64_t fence) {
    return {
        request(gpu_cmd::set_scanout, fence), {0, 0, mode.width, mode.height}, scanout, resource};
}

inline Flush flush(uint32_t resource, Damage rectangle, uint64_t fence) {
    return {request(gpu_cmd::flush, fence), rectangle, resource, 0};
}

inline Resource detach(uint32_t resource, uint64_t fence) {
    return {request(gpu_cmd::detach_backing, fence), resource, 0};
}

inline Resource unref(uint32_t resource, uint64_t fence) {
    return {request(gpu_cmd::unref, fence), resource, 0};
}

inline bool ok(const Header& response, size_t written, uint64_t fence) {
    return written == sizeof(response) && completed(response, gpu_reply::ok, fence);
}

struct Transfer {
    Header header;
    Damage rectangle;
    uint64_t offset;
    uint32_t resource, padding;
};

static_assert(sizeof(Transfer) == 56);

/// For RESOURCE_CREATE_2D XRGB8888 the host derives stride from the resource
/// width. TRANSFER_TO_HOST_2D has a byte offset but no guest stride field.
/// The QEMU 2D backend indexes these transfers with 32-bit byte offsets.
inline bool transfer(Mode mode, uint64_t stride, uint64_t bytes, uint32_t resource,
                     Damage rectangle, uint64_t fence, Transfer& out) {
    if (!resource || !fits(mode, stride, bytes) || stride != uint64_t(mode.width) * 4 ||
        mode.height > UINT32_MAX / stride || !inside(mode, rectangle))
        return false;
    out = {request(gpu_cmd::transfer_to_host_2d, fence), rectangle,
           stride * rectangle.y + uint64_t(rectangle.x) * 4, resource, 0};
    return true;
}
}

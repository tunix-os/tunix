// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Virtio GPU renderer protocol for clients negotiating VirGL.
 * @see @ref virgl_transport
 */
#pragma once
#include <stdint.h>

#include <tunix/render.h>

/** VirGL-specific extension of the render wire. The protocol tag identifies
 * a command language, independent of the PCI transport or device identity. */
#define TU_VIRGL_PROTOCOL UINT64_C(0x564952474c)
#define TU_VIRGL_REVISION 3u

enum {
    TU_RENDER_VIRGL_CAPS = 11,
    TU_RENDER_VIRGL_RESOURCE,
    TU_RENDER_VIRGL_RELEASE,
    TU_RENDER_VIRGL_COMMAND,
    TU_RENDER_VIRGL_UPLOAD,
    TU_RENDER_VIRGL_DOWNLOAD,
    TU_RENDER_VIRGL_EXPORT,
    /** Attach a fenced, immutable allocation for sampling with VirGL. The
     * request carries one sample-only leaf. Release uses the usual VirGL
     * resource release operation. */
    TU_RENDER_VIRGL_IMPORT,
    /** Extended storage and transfer requests keep the packet size unchanged.
     * Legacy clients use the single-level operations above. */
    TU_RENDER_VIRGL_IMAGE,
    TU_RENDER_VIRGL_WRITE_BOX,
    TU_RENDER_VIRGL_READ_BOX,
    /** Return the transport features in completion.name, separately from host caps. */
    TU_RENDER_VIRGL_FEATURES,
    /** Opt in before first submit. Reserve the last cache line of the mapped
     * lane for an advisory timeline. COMMAND success then means enqueued. */
    TU_RENDER_VIRGL_STREAM,
    /** Check or wait for an earlier command on this connection only. */
    TU_RENDER_VIRGL_WAIT,
    /** Persistent buffer, using arguments.image. Success returns a local
     * name and a one-use, image-bound display mapping identity in lane[0:8]. */
    TU_RENDER_VIRGL_STORAGE,
    /** Allocate or replace this stream's dedicated pixel-transfer pages.
     * arguments.lane.bytes must be page aligned. Zero relinquishes them.
     * Detach the previous mapping before replacement. Success returns an
     * image-bound attachment identity in the ordinary lane's first 8 bytes. */
    TU_RENDER_VIRGL_TRANSFER_LANE,
    /** Like WRITE_BOX/READ_BOX, but accessing the dedicated data pages.
     * Keep pixels stable through completion. No commands use these pages. */
    TU_RENDER_VIRGL_WRITE_DIRECT,
    TU_RENDER_VIRGL_READ_DIRECT,
    /** Optional streaming WRITE_DIRECT. The reply confirms enqueue only.
     * Keep this range stable until WAIT or the shared timeline retires
     * the request sequence. READ_DIRECT remains synchronous. */
    TU_RENDER_VIRGL_QUEUE_UPLOAD
};

/** A submit can contain one full Mesa VirGL command buffer, including its
 * transfer tail. This bounds one turn of validation and submission. */
#define TU_RENDER_VIRGL_COMMAND_BYTES ((64u * 1024u + 1024u) * 4u)

/** Version 2 Gallium VirGL subset. Device format/target values use the
 * negotiated VirGL capset. This profile accepts private buffers and linear
 * 2D textures with one mip level. Native allocation FDs use their own ABI. */
struct tunix_virgl_resource {
    uint32_t target, format, bind, width, height, reserved;
};

struct tunix_virgl_transfer {
    struct tunix_render_rect rect;
    uint32_t stride;
    uint64_t offset;
};

enum {
    TU_VIRGL_SUBRESOURCES = 1u << 0,
    TU_VIRGL_COMMANDS_3D = 1u << 1,
    TU_VIRGL_COHERENT_STORAGE = 1u << 2,
    TU_VIRGL_ASYNC = 1u << 3,
    TU_VIRGL_TRANSFER_LANE = 1u << 4,
    TU_VIRGL_QUEUE_UPLOAD = 1u << 5
};

/** Immutable VirGL storage. Width is bytes for buffers, pixels otherwise.
 * Array layers include cube faces. last_level is inclusive. Depth shrinks
 * across 3D mips, layers do not. samples of zero and one are single sample. */
struct tunix_virgl_image {
    uint32_t target, format, bind, width, height, depth, layers, last_level, samples, flags;
};

/** One subresource slice. z is a depth slice, face or layer. The offset
 * and row stride are bytes in the lane, not in device memory. Compressed
 * boxes are in texels and must cover whole blocks except at image edges. */
struct tunix_virgl_box {
    struct tunix_render_rect rect;
    uint32_t stride;
    uint64_t offset;
    uint32_t level, z;
};

/** Private requests keep the common prefix and total size. LANE uses the
 * common wire encoding. Never cast a live packet between the two types. */
struct tunix_virgl_request {
    uint64_t sequence;
    uint32_t operation, reserved;

    union {
        uint32_t name;
        struct tunix_virgl_resource virgl_resource;
        struct tunix_virgl_transfer virgl_transfer;
        struct tunix_virgl_image image;
        struct tunix_virgl_box box;

        struct {
            uint64_t sequence;
            uint32_t block, reserved;
        } wait;

        struct {
            uint64_t bytes;
        } lane;

        struct {
            uint64_t offset;
            uint32_t count, reserved;
        } batch;

        uint8_t payload[sizeof(struct tunix_render_blit)];
    } arguments;
};

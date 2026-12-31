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
    /** Byte offset and length in arguments.batch. A rejected queued
     * command loses the context before any dependent command can run. */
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
    TU_RENDER_VIRGL_QUEUE_UPLOAD,
    /** Like TRANSFER_LANE, with a page-aligned upload prefix backed by a
     * provider-private staging resource. Direct reads use the disjoint suffix.
     * Requires TU_VIRGL_BATCH_UPLOAD. Use TRANSFER_LANE to withdraw. */
    TU_RENDER_VIRGL_COPY_LANE,
    /** One ordered stream submission. See tunix_virgl_submit. The timeline
     * covers every transfer, command and the optional snapshot as a unit. */
    TU_RENDER_VIRGL_SUBMIT,
    /** Requires TU_RENDER_PRESENT_SLOTS. Like SUBMIT with a mandatory
     * snapshot. Zero allocation registers and publishes, returning one slot
     * FD. Later calls on this context publish to the released slot without
     * passing descriptors. EBUSY or yield EAGAIN submits no commands. */
    TU_RENDER_VIRGL_PRESENT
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
    TU_VIRGL_QUEUE_UPLOAD = 1u << 5,
    TU_VIRGL_BATCH_UPLOAD = 1u << 6,
    TU_VIRGL_TIMELINE_EVENT = 1u << 7 ///< Shared wake_at and optional reuse wait hints.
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

/** With TU_VIRGL_TIMELINE_EVENT, permit an explicit refusal before any
 * effect when a spare still has a pending write. On EAGAIN, a nonzero
 * completion.name is the distance from this request's sequence back to
 * that write on the same timeline. The client can wait outside dispatch
 * and submit again with a new sequence. Unknown outcomes are never retried. */
#define TU_VIRGL_YIELD_REUSE 1u

/** Request an exact UNORM color snapshot of a presentation target. Both
 * peers must support its private acquire layout. With this bit clear the
 * driver converts to BGRA8, including for older consumers and sRGB. */
#define TU_VIRGL_NATIVE_COLOR 2u

/** The ordinary lane starts with `uploads` boxes followed by `commands`
 * bytes of the usual command language. The provider generates the DMA
 * commands. Each box references an upload range in COPY_LANE, which the
 * producer must preserve through completion. Requires TU_VIRGL_BATCH_UPLOAD
 * for nonzero uploads. A nonzero snapshot names a private render target
 * copied last into a fresh sample-only leaf. Negotiate TU_RENDER_BGRA8_ACQUIRE
 * with both endpoints before requesting this asynchronous export. */
struct tunix_virgl_submit {
    uint32_t uploads, commands, snapshot, flags;
};

/** The work quantum counts device bytes, including provider-generated
 * COPY_TRANSFER3D (15 words) and BLIT (22 words). No partial submissions. */
#define TU_VIRGL_UPLOAD_BYTES (15u * 4u)
#define TU_VIRGL_SNAPSHOT_BYTES (22u * 4u)
#define TU_VIRGL_UPLOADS_PER_SUBMIT (TU_RENDER_VIRGL_COMMAND_BYTES / TU_VIRGL_UPLOAD_BYTES)

static inline int tunix_virgl_submit_fits(struct tunix_virgl_submit batch, uint64_t lane_bytes) {
    const uint64_t encoded = (uint64_t)batch.uploads * TU_VIRGL_UPLOAD_BYTES + batch.commands +
                             (batch.snapshot ? TU_VIRGL_SNAPSHOT_BYTES : 0);
    return (!batch.flags ||
            (batch.snapshot && !(batch.flags & ~(TU_VIRGL_YIELD_REUSE | TU_VIRGL_NATIVE_COLOR)))) &&
           !(batch.commands % 4) && encoded && encoded <= TU_RENDER_VIRGL_COMMAND_BYTES &&
           (uint64_t)batch.uploads * sizeof(struct tunix_virgl_box) + batch.commands <= lane_bytes;
}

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
        struct tunix_virgl_submit submit;

        struct {
            struct tunix_virgl_submit batch;
            uint64_t allocation;
        } present;

        struct {
            uint64_t sequence;
            uint32_t block, reserved;
        } wait;

        struct {
            uint64_t bytes;
        } lane;

        struct {
            uint64_t bytes, upload_bytes;
        } copy_lane;

        struct {
            uint64_t offset;
            uint32_t count, reserved;
        } batch;

        uint8_t payload[sizeof(struct tunix_render_blit)];
    } arguments;
};

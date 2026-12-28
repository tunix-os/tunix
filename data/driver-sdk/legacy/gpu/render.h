// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

#include <tunix/render_allocation.h>

enum {
    TU_RENDER_FENCE = 1,
    TU_RENDER_NEW_TEXTURE,
    TU_RENDER_BIND_TEXTURE,
    TU_RENDER_RELEASE_TEXTURE,
    TU_RENDER_BLIT,
    TU_RENDER_LANE,
    TU_RENDER_SUBMIT,
    TU_RENDER_CLEAR,
    TU_RENDER_UPLOAD,
    TU_RENDER_DOWNLOAD,
    TU_RENDER_VIRGL_CAPS,
    TU_RENDER_VIRGL_RESOURCE,
    TU_RENDER_VIRGL_RELEASE,
    TU_RENDER_VIRGL_COMMAND,
    TU_RENDER_VIRGL_UPLOAD,
    TU_RENDER_VIRGL_DOWNLOAD,
    TU_RENDER_VIRGL_EXPORT,
    /** Attach a fenced, immutable allocation for sampling with VirGL. The
     * request carries one sample-only leaf. Release uses the usual VirGL
     * resource release operation. */
    TU_RENDER_VIRGL_IMPORT
};

struct tunix_render_rect {
    uint32_t name, x, y, width, height;
};

struct tunix_render_point {
    uint64_t context, sequence;
};

struct tunix_render_blit {
    struct tunix_render_rect source, destination;
    /** Optional exact source content dependency, scoped to the provider.
     * Zero accepts the current contents. Checked at admission before the kick. */
    struct tunix_render_point acquire;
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

struct tunix_render_request {
    uint64_t sequence;
    uint32_t operation, reserved;

    union {
        struct tunix_render_layout layout;
        uint32_t name;

        struct {
            struct tunix_render_rect rect;
            uint32_t reserved;
            uint64_t offset;
        } transfer;

        struct {
            uint32_t name, bgra;
        } clear;
        struct tunix_render_blit blit;
        struct tunix_virgl_resource virgl_resource;
        struct tunix_virgl_transfer virgl_transfer;

        /** LANE asks for a page-aligned byte extent. SUBMIT authorizes a
         * slice of blits in that extent. Keep it stable through completion. */
        struct {
            uint64_t bytes;
        } lane;

        struct {
            uint64_t offset;
            uint32_t count, reserved;
        } batch;
    } arguments;
};

#include <tunix/render_completion.h>

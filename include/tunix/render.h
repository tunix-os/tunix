#pragma once
#include <stdint.h>

/** Pass this scope to tunix_service_connect with SOCK_NONBLOCK. "render" selects
 * the oldest live render provider; "render.<decimal incarnation>" selects one. */
#define TU_RENDER_SCOPE (-4)
#define TUNIX_SERVICE_PEER_RENDER 16u

/** GPU allocation descriptors support SCM_RIGHTS and survive provider loss as
 * inert descriptions. Import checks the live driver grant and the exact file.
 * The first layout is a single packed BGRA8 image with one mip level. */
#define TU_RENDER_CREATE 0x54554701u
#define TU_RENDER_DESCRIBE 0x54554702u
#define TU_RENDER_DERIVE 0x54554703u
#define TU_RENDER_IMPORT 0x54554704u
/** Provider-only poll descriptor. HUP means the last allocation leaf retired. */
#define TU_RENDER_WATCH 0x54554705u
/** Operating GPU only. Reserve ledger bytes until final close or grant retirement. */
#define TU_RENDER_RESERVE 0x54554706u
/** Resize a provider-owned reservation. The argument points to a nonzero byte count. */
#define TU_RENDER_RESIZE_RESERVATION 0x54554707u

enum { TU_RENDER_SAMPLE = 1, TU_RENDER_TARGET = 2 };

struct tunix_render_layout {
    uint32_t width, height, rights, reserved;
};

struct tunix_render_allocation {
    uint64_t provider, grant, allocation;
    struct tunix_render_layout layout;
};

/** IMPORT takes a leaf descriptor on the operating GPU descriptor. */
struct tunix_render_import {
    int32_t fd;
    uint32_t reserved;
    struct tunix_render_allocation allocation;
};

/** The render endpoint opens one offscreen context. Sequences start at one. */
struct tunix_render_opened {
    uint64_t provider, context;
};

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

struct tunix_render_completion {
    uint64_t sequence;
    uint32_t error, name;
};

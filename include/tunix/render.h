// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Common render request envelope and optional 2D operations.
 * @see @ref render_contract
 */
#pragma once
#include <stdint.h>

#include <tunix/render_allocation.h>
#include <tunix/render_completion.h>
#include <tunix/render_provider.h>
#include <tunix/render_sync.h>

/** Common, optional 2D controls. Device command streams have their own
 * protocol and argument types. New clients identify the provider first. */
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
    TU_RENDER_IDENTIFY = 0x10000,
    /** Attach one presentation slot FD. Exactly one context can claim it,
     * once. Returns the consumer's shared control page. Keep the slot open. */
    TU_RENDER_CLAIM_SLOT,
    /** Resolve arguments.slot on the claiming context. Success consumes the
     * right to pin this point and returns an immutable queued snapshot FD. */
    TU_RENDER_ACQUIRE_SLOT,
    /** Ordered control operations. Only FD-free data commands use the queue. */
    TU_RENDER_OPEN_QUEUE,
    TU_RENDER_CLOSE_QUEUE
};

/** First words of a consumer-only, shared page per presentation slot.
 * The driver release-stores the exact producer sequence after enqueue.
 * The consumer acquire-loads it on attachment, then release-stores that
 * sequence to released after its final use, before wl_buffer.release.
 * Neither word is evidence of a GPU completion. The driver keeps the
 * authoritative identity, timeline and hardware receipt privately. */
struct tunix_render_slot_status {
    uint64_t published;
    uint64_t released;
};

struct tunix_render_rect {
    uint32_t name, x, y, width, height;
};

struct tunix_render_blit {
    struct tunix_render_rect source, destination;
    /** Optional exact source content dependency, scoped to the provider.
     * Zero accepts the current contents. Checked at admission before the kick. */
    struct tunix_render_point acquire;
};

/** Common request framing. A LANE is optional. A protocol can use the
 * same envelope for private messages without extending this union. */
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
        struct {
            uint32_t version, size;
        } identify;

        struct {
            uint64_t allocation, sequence;
        } slot;

        struct {
            uint64_t offer; ///< The connecting side's binding identity on OPEN_QUEUE.
        } queue;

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

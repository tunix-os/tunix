// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Endpoint identification and negotiated image exchange capabilities.
 * @see @ref render_contract
 */
#pragma once
#include <tunix/render_completion.h>

/** SOL_SOCKET, read-only uint64_t. The connecting endpoint can read its
 * kernel-selected render incarnation. Zero on unrelated transports. */
#define TUNIX_SO_RENDER_PROVIDER 0x54550003

/** IDENTIFY is the first optional request after tunix_render_opened. The
 * client supplies the description version and available bytes. Success is
 * one record with no descriptors. Failure is an ordinary completion.
 * Registration and lookup use the authenticated render scope. None of
 * these descriptive fields convey authority to open or map an object. */
#define TU_RENDER_PROVIDER_VERSION 1u

enum {
    TU_RENDER_ACCELERATED = 1u << 0, ///< Device execution, independent of scanout.
    TU_RENDER_SHARED_LANE = 1u << 1, ///< Supports the common LANE operation.
    TU_RENDER_BLITS = 1u << 2,       ///< Common 2D texture operations and blit batches.
    TU_RENDER_TIMELINE = 1u << 3,    ///< Optional release/acquire completion word.
    TU_RENDER_DMA = 1u << 4,         ///< Can lend revocable transfer memory.
    TU_RENDER_APERTURE = 1u << 5,    ///< Can lend ranges of a device memory window.
    /** Set only by an intermediary which understands queued snapshots.
     * Earlier bridges blindly intersect live renderer and display masks. */
    TU_RENDER_BRIDGE_ACQUIRE = 1u << 6,
    /** Persistent registrations. A slot is a control capability, never an
     * immutable layout. Only advertise it to consumers which negotiate it. */
    TU_RENDER_PRESENT_SLOTS = 1u << 7,
    TU_RENDER_QUEUES = 1u << 8, ///< Optional SQ/CQ transport, see tunix/render_queue.h.
    /** A bridge that validates the additional private color layouts. A
     * BGRA-only bridge may have simply forwarded a newer provider's mask. */
    TU_RENDER_BRIDGE_COLOR = 1u << 9,
};

/** Intersection with the layout mask advertised by the display consumer.
 * New bits describe interoperable exchange contracts, never internal formats. */
#define TU_RENDER_BGRA8_V1 UINT64_C(1)
#define TU_RENDER_LINEAR_V2 (UINT64_C(1) << 1)
/** Packed private BGRA8 with a provider-enforced acquire at first use.
 * Negotiate separately from the already completed BGRA8_V1 path. */
#define TU_RENDER_BGRA8_ACQUIRE (UINT64_C(1) << 2)
/** Wayland device bit for persistent slots resolved to one negotiated
 * private color layout. The original contract supports BGRA8 only.
 * Never put this bit in the provider's immutable imports/exports masks. */
#define TU_RENDER_COLOR_SLOT (UINT64_C(1) << 3)
#define TU_RENDER_BGRA8_SLOT TU_RENDER_COLOR_SLOT ///< Original spelling, same wire bit.
/** Additional packed private color layouts, each with the same acquire
 * contract as BGRA8. X means opaque, including when sampled by a shader.
 * Negotiate each independently. The legacy allocation ioctl cannot describe
 * these layouts. Use TU_RENDER_DESCRIBE_IMAGE and TU_RENDER_IMPORT_IMAGE. */
#define TU_RENDER_BGRX8_ACQUIRE (UINT64_C(1) << 4)
#define TU_RENDER_RGBA8_ACQUIRE (UINT64_C(1) << 5)
#define TU_RENDER_RGBX8_ACQUIRE (UINT64_C(1) << 6)
#define TU_RENDER_PRIVATE_COLOR_ACQUIRE                                                            \
    (TU_RENDER_BGRA8_ACQUIRE | TU_RENDER_BGRX8_ACQUIRE | TU_RENDER_RGBA8_ACQUIRE |                 \
     TU_RENDER_RGBX8_ACQUIRE)

struct tunix_render_provider {
    struct tunix_render_completion result; ///< name is zero. Sequence matches IDENTIFY.
    uint32_t version, size;                ///< Description version and complete size in bytes.
    uint64_t provider, context;            ///< Must match the opening record.
    uint64_t protocol;                     ///< Nonzero wire family tag from the backend header.
    uint32_t revision;                     ///< Exact protocol revision, independent of the SDK.
    uint32_t flags;                        ///< Optional capabilities. Ignore unknown bits.
    uint64_t imports, exports;             ///< Supported immutable allocation layouts.
};

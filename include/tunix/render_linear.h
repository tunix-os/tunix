// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Sealed CPU snapshots for the linear image provider.
 * @see @ref render_contract
 */
#pragma once
#include <tunix/render_image.h>
#include <tunix/render_provider.h>

/** CPU snapshot exchange. Neither side needs a display, a device command
 * stream, or writable access to the other's pages. Header and completion
 * framing follow render.h. Opcodes are local to this negotiated protocol. */
#define TU_LINEAR_PROTOCOL UINT64_C(0x4c494e454152)
#define TU_LINEAR_REVISION 1u

enum {
    /** Send an immutable memfd with one pitched 32-bit color plane. Seal
     * WRITE, SHRINK, GROW and SEAL before sending. The entire object,
     * including padding, will be visible to holders of the returned leaf. */
    TU_LINEAR_EXPORT = 0x20000,
    /** Send one SAMPLE snapshot leaf and no arguments. Returns the sealed
     * pixels described by the leaf. No provider command is required to wait. */
    TU_LINEAR_IMPORT
};

struct tunix_linear_request {
    uint64_t sequence;
    uint32_t operation, reserved;
    uint32_t width, height, format, flags;
    struct tunix_render_plane plane;
    uint64_t bytes;
    uint64_t padding;
};

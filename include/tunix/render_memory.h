// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Provider memory operations on the operating grant descriptor.
 * @see @ref render_contract
 */
#pragma once
#include <stdint.h>

#include <tunix/display_surface.h>

/** GPU driver operating descriptor only. The argument is tunix_display_surface.
 * INFO reports usable bytes, never a bus address. OFFER grants a page-aligned
 * subrange of a fenced mapping to an authenticated render connection, using
 * the cache type returned by the device. WITHDRAW completes CPU invalidation
 * before the provider unmaps the device resource. */
#define TU_RENDER_WINDOW_IOCTL 0x54554708u

enum {
    TU_RENDER_WINDOW_INFO = 1,
    TU_RENDER_WINDOW_OFFER_WB,
    TU_RENDER_WINDOW_OFFER_WC,
    TU_RENDER_WINDOW_OFFER_UC,
    TU_RENDER_WINDOW_WITHDRAW,
    /** Fresh zeroed, bidirectional DMA RAM. TRANSFER takes an accepted
     * render FD and returns a mapping identity. PRIVATE has peer=-1 and
     * maps the pages only for the driver. Retire device references before
     * releasing by identity (transfer) or by IOVA offset (private). */
    TU_RENDER_WINDOW_TRANSFER = 0x100,
    TU_RENDER_RELEASE_TRANSFER,
    TU_RENDER_PRIVATE,
    TU_RENDER_RELEASE_PRIVATE
};

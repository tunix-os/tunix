// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Physical login screen-sharing grants. Only the compositor admitted on
 * the active seat can hold these descriptors. The compositor owns the
 * consent UI, validates pixel bounds and performs copies in userspace.
 */
#pragma once

#include <stdint.h>

/** Capture operation in the native service-control interface. */
#define TU_SERVICE_CAPTURE 30u
/** Permit successive frames until revocation. Zero authorizes one frame. */
#define TU_CAPTURE_STREAM 1u

/** The identity of the selected display and the consenting client. Dimensions
 * are physical pixels in untransformed buffer coordinates. A grant never
 * follows a replacement device or a resized/rotated source. */
struct tunix_capture_source {
    uint64_t provider;  /**< Display provider incarnation in the active seat inventory. */
    uint64_t revision;  /**< Inventory revision used when opening the output lease. */
    uint64_t output;    /**< Stable output identity within that provider. */
    uint32_t width;     /**< Source width in physical pixels, before any crop. */
    uint32_t height;    /**< Source height in physical pixels, before any crop. */
    uint32_t transform; /**< Wayland output transform at consent time. */
    uint32_t flags;     /**< Zero or TU_CAPTURE_STREAM. */
    int32_t pid;        /**< PID from the accepted connection's peer credentials. */
    uint32_t uid;       /**< Peer UID. Must match the active login's account. */
};

#ifdef __cplusplus
static_assert(sizeof(tunix_capture_source) == 48);
extern "C" {
#endif

/** After explicit consent, bind one source to an accepted Wayland stream.
 * The compositor retains the socket. The kernel derives the peer's login,
 * process incarnation and image from that socket and checks the claimed peer.
 * Returns a private CLOEXEC descriptor or -1 and errno. close() to revoke. */
int tunix_capture_grant(int accepted_socket, const struct tunix_capture_source*);
/** Check an exact frame immediately before copying it into client memory.
 * Returns 0 on success. One-shot grants are consumed even if the subsequent
 * copy fails. On failure (-1, errno), destroy the grant and stop the session. */
int tunix_capture_deliver(int grant, const struct tunix_capture_source*);

#ifdef __cplusplus
}
#endif

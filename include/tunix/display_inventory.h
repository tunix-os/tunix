// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

/** Delegated userspace compositor. Only the display endpoint is visible. */
#define TUNIX_SERVICE_PEER_DISPLAY 32u
#define TU_SERVICE_DELEGATE_DISPLAY 20u
#define TU_SERVICE_PARK_DISPLAY_TERMINAL 22u
#define TU_SERVICE_START_DISPLAY_POLICY 23u
#define TU_ROLE_DISPLAY_POLICY 12u

#ifdef __cplusplus
extern "C" {
#endif
/** Signed init may install an image-bound display lookup descriptor in a
 * live child. Returns its close-on-exec descriptor number in the child. */
int tunix_delegate_display(int gpu_scope, int32_t child);
/** Withdraw the text scanout after fencing its last submission. Terminal
 * descriptors and the text renderer's cells survive the handoff. */
int tunix_park_display_terminal(void);
/** Signed init starts display-srv with re-delegation authority on exactly
 * the selected GPU generation. Neither device access nor launch authority
 * for another controlled service is carried by this descriptor. */
int tunix_start_display_policy(int gpu_scope);
#ifdef __cplusplus
}
#endif

/** Private driver discovery response for the signed supervisor or a terminal
 * holding a delegated lookup scope. One record follows for each wire scanout.
 * Width and height describe the last committed console mode, or the detected
 * boot mode before the first commit. Enrollment rechecks these dimensions. */
struct tunix_display_inventory {
    uint32_t version, count;
    uint64_t provider;
};
struct tunix_display_connector {
    uint32_t enabled, width, height, edid_bytes;
};

/** After discovery the supervisor requests one advertised connector. The
 * connection owns the output until closed. First full presentation commits
 * the mode. Closing withdraws the mapping and retires the host resource. */
struct tunix_display_open {
    uint32_t version, connector, width, height;
    uint64_t provider, command_pages;
};
struct tunix_display_offer {
    uint32_t version, error;
    uint64_t identity, command_offset, bytes;
};

/** Modeset commands on the existing output session. PREPARE returns an offer
 * without new event pages. The next full presentation commits the candidate,
 * with a completion event followed by a status packet. RELEASE acknowledges
 * CPU release and retires the nonvisible front. Session teardown handles both
 * resources if a peer disappears. */
enum { TU_DISPLAY_MODE_PREPARE = 1, TU_DISPLAY_MODE_RELEASE };
struct tunix_display_mode_request {
    uint32_t version, operation, width, height;
    uint64_t command_pages;
};

/** Open version 2 on the authenticated display endpoint with zero command
 * pages. Each frame carries a sample-capable render allocation via SCM_RIGHTS.
 * The driver copies GPU-to-GPU into its own front, then replies with errno.
 * Texture dimensions select the scanout size. A zero point selects its current
 * contents. EOF releases the output and retires both driver-owned fronts. */
#define TU_DISPLAY_GPU_SESSION 2u
struct tunix_display_gpu_frame {
    uint64_t context, sequence;
};

/** Synchronous fenced scanout with an image-bound output lease. Delegated
 * compositors present at the dimensions admitted by begin. */
struct tunix_gpu_output {
    int fd;
    uint32_t width, height;
    uint64_t provider;
};

/** Software composition directly into an authorized XRGB8888 surface. Keep
 * the owner serialized and cease drawing if the presentation call fails. */
struct tunix_pixel_output {
    uint32_t* pixels;
    uint32_t width, height, stride;
    void* lease;
};
struct tunix_display_damage {
    uint32_t x, y, width, height;
};
#ifdef __cplusplus
extern "C" {
#endif
/** Enroll the current image on an advertised connector of the authorized
 * scope. Returns -1 with errno on failure. The stride is in bytes. */
int tunix_display_begin(int scope, unsigned connector, struct tunix_pixel_output*);
/** An empty damage list requests a full frame. Successful return releases
 * the source pixels for the next draw. Call end after an uncertain failure. */
int tunix_display_present(struct tunix_pixel_output*, const struct tunix_display_damage*, size_t);
/** Withdraw the surface and wait for the driver to release the output. */
int tunix_display_end(struct tunix_pixel_output*);
int tunix_display_begin_gpu(int scope, unsigned connector, struct tunix_gpu_output*);
int tunix_display_present_gpu(const struct tunix_gpu_output*, int allocation);
int tunix_display_end_gpu(struct tunix_gpu_output*);
#ifdef __cplusplus
}
#endif

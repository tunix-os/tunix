#pragma once
#include <tunix/display_inventory.h>

/** Optional control-lane request after v1 discovery. Ordinals address one
 * snapshot only. A nonzero revision requires that exact snapshot. Output and
 * timing identities are opaque, scoped to the provider and its revision. */
#define TU_DISPLAY_HAS_METADATA 8u
#define TU_DISPLAY_QUERY_METADATA 4u
#define TU_DISPLAY_CHECKED_OPEN 5u
/** Once per provider incarnation, the supervisor nominates its bootstrap seat.
 * Later delegated clients receive the marked output in their scoped inventory. */
#define TU_DISPLAY_BIND_SEAT 6u
#define TU_DISPLAY_SEAT_OUTPUT 16u
/** Signed display policy can inspect and bind through its own delegated scope. */
#define TU_DISPLAY_POLICY_SELECT 64u
struct tunix_display_seat_selection {
    uint32_t version, connector;
    uint64_t provider, revision, output;
};
struct tunix_display_query {
    uint32_t version, connector, mode, reserved;
    uint64_t provider, revision;
};
struct tunix_display_metadata {
    uint32_t version, error;
    uint64_t provider, revision, output, timing;
    uint32_t modes, width, height, refresh_mhz, physical_width_mm, physical_height_mm;
    uint32_t flags, reserved;
    /** Exact renderer and immutable allocation layouts this output accepts.
     * A display-only output leaves both fields zero. */
    uint64_t render_provider, import_layouts;
};
#define TU_DISPLAY_IMPORT_BGRA8_V1 1ull
enum {
    TU_DISPLAY_CONNECTED = 1,
    TU_DISPLAY_CURRENT_MODE = 2,
    TU_DISPLAY_PREFERRED_MODE = 4,
    TU_DISPLAY_CUSTOM_MODE = 8,
    TU_DISPLAY_RENDER_IMPORT = 16
};
/** Physical VT control. Query enumerates modes on the selected connector.
 * Set requires the provider, revision, output and timing returned by query. */
#define TU_DISPLAY_TIMING_IOCTL 0x54554405u
enum { TU_DISPLAY_TIMING_QUERY = 1, TU_DISPLAY_TIMING_SET };
struct tunix_display_timing_control {
    uint32_t operation, mode;
    struct tunix_display_metadata record;
};
/** Candidate for the existing prepare/paint/commit/release transaction. */
struct tunix_display_timing_request {
    struct tunix_display_mode_request mode;
    uint64_t revision, output, timing;
};
struct tunix_display_checked_open {
    uint32_t version, reserved;
    uint64_t revision, output, timing;
    struct tunix_display_open session;
};
#ifdef __cplusplus
extern "C" {
#endif
/** Read one mode of a scoped connector. Pass zero revision to start a walk.
 * Zero refresh or physical extent denotes unavailable information. */
int tunix_display_query_output(int scope, const struct tunix_display_query*,
                               struct tunix_display_metadata*);
/** Begin a lease and return metadata validated at admission. Legacy display
 * providers supply dimensions and provider identity with revision zero. */
int tunix_display_begin_output(int scope, unsigned connector, struct tunix_pixel_output*,
                               struct tunix_display_metadata*);
int tunix_display_begin_gpu_output(int scope, unsigned connector, struct tunix_gpu_output*,
                                   struct tunix_display_metadata*);
/** Send the lease request on a connection whose inventory was consumed. */
int tunix_display_request_output(int scope, int fd, const struct tunix_display_open*,
                                 const struct tunix_display_connector*, struct tunix_display_metadata*);
#ifdef __cplusplus
}
#endif

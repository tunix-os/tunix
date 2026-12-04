#pragma once
#include <stdint.h>

/** Private driver discovery response for the signed supervisor or a terminal
 * holding a delegated lookup scope. One record follows for each wire scanout.
 * Mode changes and renderer enrollment require separate transactions. */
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

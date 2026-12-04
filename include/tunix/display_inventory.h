#pragma once
#include <stdint.h>

/** Initial private driver discovery response. Only the signed supervisor can
 * read the startup snapshot. One record follows for each wire scanout.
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

#pragma once
#include <stdint.h>

/* Private signed terminal-provider observation plane, not an application ABI.
 * Kernel control is read-only in the provider; provider status grants no rights.
 * One record per retained pair, indexed only by a checked CREATE message. */
enum { TU_PTY_RECORDS = 256 };

struct __attribute__((aligned(64))) tunix_pty_watch {
    uint64_t identity; ///< Kernel-published terminal identity for this slot.
    uint32_t waiters;  ///< Kernel-owned poll/mediated observers; enrollment uses a full fence.
    uint8_t reserved[52];
};

struct __attribute__((aligned(64))) tunix_pty_status {
    uint32_t readable; ///< Slave POLLIN/POLLOUT bits, then master bits shifted left four.
    uint32_t lflag;    ///< Published slave termios flags, including TOSTOP.
    uint8_t reserved[56];
};

struct tunix_pty_plane {
    uint64_t watches, statuses; ///< Provider virtual addresses; watch mapping is read-only.
};
#ifdef __cplusplus
static_assert(sizeof(tunix_pty_watch) == 64 && sizeof(tunix_pty_status) == 64);
#endif

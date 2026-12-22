// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** Native PTY controls on a master description. INFO is observational; GRANT,
 * LOCK and OPEN_PEER require TU_RIGHT_PTY_PEER as well as ioctl authority.
 * OPEN_PEER returns a new descriptor in the same original attachment view,
 * with rights attenuated from the master. It performs no pathname lookup. */
enum {
    TU_PTY_INFO = 0x5480,
    TU_PTY_GRANT = 0x5481,
    TU_PTY_LOCK = 0x5482,
    TU_PTY_OPEN_PEER = 0x5483,
    TU_PTY_SLAVE = 0,
    TU_PTY_MASTER = 1
};

/** Version-1 observation record; identity is never a capability or a pointer. */
struct tunix_pty_info {
    uint32_t version, bytes; ///< Version 1 and exact record size.
    uint32_t number, side;   ///< Nonrecycled /dev/pts number and TU_PTY_MASTER/SLAVE.
    uint32_t locked;         ///< Nonzero while new slave opens are forbidden.
    uint32_t uid, gid;       ///< Current slave inode ownership, not caller credentials.
    uint32_t reserved;       ///< Zero; applications must not infer authority from this record.
    uint64_t identity;       ///< Observation identity shared with process terminal queries.
};
#ifdef __cplusplus
static_assert(sizeof(tunix_pty_info) == 40);
#endif

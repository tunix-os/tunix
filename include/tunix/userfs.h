// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdint.h>

/**
 * @file
 * Private mount and worker transport for providers speaking FUSE 7.
 * Applications use ordinary filesystem calls. The provider normally uses
 * libfuse3. All numbers and byte counts are native endian.
 */
enum { TU_USERFS = 594, TU_UF_VERSION = 1 };

enum {
    TU_UF_MOUNT,   ///< Directory fd + mount options -> close-on-exec connection fd.
    TU_UF_UNMOUNT, ///< fd = -1, argument = mountpoint string. Requires mount owner.
    TU_UF_MAP,     ///< Allocate a reusable exchange slot in the serving process.
    TU_UF_RECEIVE, ///< Wait for a submission in this slot, returning wire bytes.
    TU_UF_REPLY,   ///< Consume one completion. Argument is slot base, size in bytes.
    TU_UF_DETACH,  ///< Shut down this connection, including inherited views.
    TU_UF_STOP,    ///< Abort further requests and wake waiters during event-loop teardown.
    TU_UF_ABORT,   ///< Owner/administrator recovery. Abort all views of this connection.
    TU_UF_QUERY,   ///< Read connection statistics into tunix_userfs_stats.
    TU_UF_UNMAP    ///< Return a quiescent slot by base address. Size must be zero.
};

enum {
    TU_UF_READONLY = 1,    ///< Reject write opens and mutations before dispatch.
    TU_UF_ALLOW_OTHER = 2, ///< Administrator only. Mode checks are always active.
    TU_UF_WRITEBACK = 4,   ///< Offer kernel writeback caching in INIT.
    TU_UF_AUTO_UNMOUNT = 8 ///< Withdraw the mount on provider death.
};

struct tunix_userfs_options {
    uint32_t version;   ///< TU_UF_VERSION.
    uint32_t flags;     ///< Bitwise OR of the mount options above.
    uint32_t max_read;  ///< Bytes, zero selects the negotiated maximum.
    uint32_t max_pages; ///< Data pages per slot, zero selects the system default.
};

/**
 * Slots are caller-exclusive until returned to the provider's worker pool.
 * Each exchange holds one FUSE frame at offset zero. The kernel owns request
 * IDs and capacity. A reply may use any slot on the same connection.
 * The provider must retire all references before UNMAP. A successful UNMAP
 * invalidates the address, which may be reused by a subsequent mapping.
 */
struct tunix_userfs_slot {
    uintptr_t address; ///< Exact slot base, valid only in the provider's process image.
    uint64_t capacity; ///< Bytes, including room for the FUSE header.
};

/// Connection counters exclude INIT and unsolicited invalidations.
struct tunix_userfs_stats {
    /// Dispatched requests, received replies and the corresponding wire bytes.
    uint64_t submissions, completions, input_bytes, output_bytes;
    /// Queued, issued, peak combined calls and currently mapped exchange slots.
    uint64_t waiting, outstanding, peak, slots;
    /// Dispatched requests of each kind. A single FORGET can retire many lookups.
    uint64_t lookups, reads, writes, forgets;
};

#ifdef __cplusplus
extern "C" {
#endif
/**
 * Perform one provider operation. MOUNT takes a directory fd. UNMOUNT and
 * ABORT take fd = -1 and a pathname including its terminating NUL. Other
 * operations take the connection fd. For structures, pass the address in
 * argument and sizeof(structure) in size. For frame I/O pass the exact slot
 * base and the receive capacity or reply length in bytes. Unused arguments
 * are zero. RECEIVE may block and is interruptible.
 *
 * @return Connection fd, wire byte count, or zero on success. Returns -1
 * and sets errno on failure. EBUSY means the slot is in use. ENODEV on
 * receive ends service. ENOENT on reply means the request is no longer live.
 */
long tunix_userfs(unsigned operation, int fd, uintptr_t argument, uint64_t size);
#ifdef __cplusplus
}
#endif

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Native, descriptor-scoped filesystem administration.
 * Namespace inspect/copy/join rights do not grant mount control. Handles are
 * transferable, mandatory CLOEXEC and retain their original namespace/subtree.
 * Sources include disk0p1, tunix:disk0p1, tunix:<filesystem-uuid>, UUID=, PARTUUID= and LABEL=.
 */
#pragma once
#include <stdint.h>
#include <tunix/fs_info.h>

enum {
    TU_MOUNT_VERSION = 1,
    TU_MOUNT_ATTACH = 1,
    TU_MOUNT_DETACH = 2,
    TU_MOUNT_DELEGATE = 4,
    TU_MOUNT_RIGHTS = 7
};

enum {
    TU_MOUNT_OPEN = 0,
    TU_MOUNT_NARROW = 1,
    TU_MOUNT_ADD = 2,
    TU_MOUNT_REMOVE = 3,
    TU_MOUNT_SNAPSHOT = 4,
    TU_MOUNT_CHECK = 5,
    TU_MOUNT_BOOT_CHECK_FD = 6, ///< Signed init only: exclusive offline partition FD for fsck.
    TU_MOUNT_BOOT_FSTAB = 7,    ///< Signed init: read the candidate root table before mounting.
    TU_MOUNT_BOOT_ACTIVATE = 8, ///< Signed init: adopt the checked candidate as the system root.
    TU_MOUNT_SYNC = 9, ///< Flush this namespace. Ambient only, handle=-1.
    TU_MOUNT_SYNCFS = 10, ///< Flush one filesystem. Handle is an ordinary FD with TU_RIGHT_SYNC.
    /** Signed init only. Open a disposable checker view of the candidate root.
     * Submit this FD as BOOT_FSTAB.handle after journal-only recovery. */
    TU_MOUNT_BOOT_PREVIEW_FD = 11,
    /** Consume a TU_STORAGE_BROKER_MEDIA ticket from the same unlocked
     * physical compositor. Only handle is supplied. The kernel derives the
     * source, type, restrictions and path under `/run/media/UID/PARTITION_ID`.
     * A successful return is zero. Never replay on an uncertain outcome. */
    TU_MOUNT_MEDIA = 12,
    /** Observe the caller's current mount namespace. Returns a nonblocking,
     * close-on-exec descriptor with no authority to change or enter the
     * namespace. Use handle=-1. Open before taking the initial SNAPSHOT.
     * POLLIN means the topology changed. Read a uint64_t revision to
     * acknowledge all changes through that revision, then refresh SNAPSHOT.
     * EAGAIN means there is nothing to acknowledge. Duplicates share a cursor. */
    TU_MOUNT_WATCH = 13
};

enum {
    TU_MOUNT_RO = TU_FS_READONLY,
    TU_MOUNT_NOSUID = TU_FS_NOSUID,
    TU_MOUNT_NOEXEC = TU_FS_NOEXEC,
    TU_MOUNT_NODEV = TU_FS_NODEV,
    TU_MOUNT_OPTIONS = 15
};

/** Journal policy belongs to the backing filesystem. New attachments may
 * specify a compatible subset, but cannot reconfigure existing open files.
 * OPEN/NARROW use ALLOW_JOURNAL in allowed_options to delegate configuration.
 * CHECK uses the individual field masks. Commit intervals are in seconds. */
enum {
    TU_MOUNT_ALLOW_JOURNAL = 1u << 4,
    TU_MOUNT_DATA_ORDERED = 1u << 4,
    TU_MOUNT_DATA_WRITEBACK = 2u << 4,
    TU_MOUNT_DATA_JOURNAL = 3u << 4,
    TU_MOUNT_DATA_MASK = 3u << 4,
    TU_MOUNT_FAST_COMMIT = 1u << 6,
    TU_MOUNT_NOFAST_COMMIT = 2u << 6,
    TU_MOUNT_FAST_MASK = 3u << 6,
    TU_MOUNT_COMMIT_SHIFT = 8,
    TU_MOUNT_COMMIT_DEFAULT = 5
};
#define TU_MOUNT_COMMIT_MASK (UINT32_MAX << TU_MOUNT_COMMIT_SHIFT)
#define TU_MOUNT_JOURNAL_OPTIONS (TU_MOUNT_DATA_MASK | TU_MOUNT_FAST_MASK | TU_MOUNT_COMMIT_MASK)

/** One immutable snapshot row. IDs are descriptive and never authorize edits.
 * target is absolute within the captured namespace. A snapshot does not pin
 * attachments after capture and cannot keep a filesystem busy. */
struct tunix_mount_record {
    uint64_t namespace_id;      ///< Captured namespace incarnation, never join authority.
    uint64_t attachment;        ///< Exact nonrecycled attachment identity.
    uint64_t filesystem;        ///< Backing st_dev identity, shared by compatible aliases.
    uint64_t parent;            ///< Parent attachment identity; zero for namespace root.
    uint32_t options, reserved; ///< Effective TU_MOUNT_* policy; reserved output is zero.
    char source[128], type[16], target[1024]; ///< NUL-terminated descriptive strings.
};

/** Fixed v1 request. Unused scalars are zero; unused strings are empty. OPEN/NARROW return a descriptor;
 * SNAPSHOT returns a readable descriptor containing complete fixed-size records.
 * BOOT_FSTAB returns the candidate root table as a readable byte stream.
 * BOOT_CHECK_FD returns a bounded offline checker FD for source. Target "/" also
 * requires it to match the bootstrap candidate. BOOT_ACTIVATE applies options
 * to the candidate root. All three boot operations require the signed init role.
 * allowed_options permits optional restrictions to be omitted; bits outside it
 * are mandatory on every delegated attachment. Empty source grants all volumes
 * for OPEN, or preserves the parent's volume scope for NARROW. */
struct tunix_mount_request {
    uint32_t version, bytes, operation;
    int32_t handle;
    uint32_t rights;          ///< OPEN/NARROW authority subset; zero for edits.
    uint32_t allowed_options; ///< Delegation ceiling; CHECK uses this as policy comparison mask.
    uint32_t options;         ///< Requested attachment restrictions or CHECK expected policy.
    uint32_t reserved;        ///< Must be zero.
    char source[128], type[16], target[1024]; ///< Target is interpreted in the captured namespace.
};

#ifdef __cplusplus
static_assert(sizeof(tunix_mount_record) == 1208 && sizeof(tunix_mount_request) == 1200);
extern "C" {
#endif
/** Returns a new FD for opens, narrowing, snapshots and watches, zero for edits/CHECK; -1 and errno
 * on failure. No checked-copy output occurs after a mount edit commits. */
int tunix_mount_control(const struct tunix_mount_request*);
#ifdef __cplusplus
}
#endif

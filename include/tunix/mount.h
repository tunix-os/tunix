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
    TU_MOUNT_BOOT_ACTIVATE = 8  ///< Signed init: adopt the checked candidate as the system root.
};

enum {
    TU_MOUNT_RO = TU_FS_READONLY,
    TU_MOUNT_NOSUID = TU_FS_NOSUID,
    TU_MOUNT_NOEXEC = TU_FS_NOEXEC,
    TU_MOUNT_NODEV = TU_FS_NODEV,
    TU_MOUNT_OPTIONS = 15
};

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
/** Returns a new FD for opens, narrowing and snapshots, zero for edits/CHECK; -1 and errno
 * on failure. No checked-copy output occurs after a mount edit commits. */
int tunix_mount_control(const struct tunix_mount_request*);
#ifdef __cplusplus
}
#endif

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** Installed immutable launch generation. Digest zero in the array identifies
 * the entry executable by position. Remaining digests cover the interpreter,
 * libraries and explicit runtime modules. All addresses are copied at publish. */
struct tunix_cap_generation {
    uint32_t version, size;
    uint64_t generation;
    uint32_t launcher_uid, run_uid, run_gid, service_flags;
    /** Host-order low-port sets, IPv4 followed by IPv6. Bit zero is reserved. */
    uint64_t tcp_bind[2][16];
    uint64_t member_count, digests;
    uint64_t argument_bytes, arguments; ///< Packed NUL-terminated arguments following argv[0].
    char name[129];
    char entry[4096];
};

enum tunix_cap_operation {
    TU_CAP_PUBLISH,
    TU_CAP_DISABLE,
    TU_CAP_RUN,
    TU_CAP_STATUS,
    TU_CAP_FORK_MONITOR,
    TU_CAP_FORK_SESSION,
    TU_CAP_ADMIT_SESSION,
    TU_CAP_ADMIT_SESSION_VECTOR,
    /** Boot-namespace administrator only. Add/remove one 32-byte Linux
     * qualification measurement. No privilege or profile is conferred. */
    TU_CAP_LINUX_APPROVE,
    TU_CAP_LINUX_WITHDRAW
};

#define TU_CAP_COMPAT_VIEW 1u
#define TU_CAP_PROFILE_SCOPE (-3) /* TU_NS_COMPAT: use the process-bound compatibility grant. */

#define TU_CAP_REMOTE_AUTH 2u /* Scoped password checks at the signed account service. */

#define TU_CAP_SESSION_LISTENER 4u
#define TU_CAP_SESSION_MONITOR 8u
#define TU_CAP_JIT_CODE 16u /**< One-way draft publication only. */

/** Issued only by the signed account provider after authenticating its exact peer. */
struct tunix_remote_identity {
    uint64_t process, image;
    int32_t pid;
    uint32_t uid, gid, group_count, groups[16];
    char name[33];
};

/** Extended signed-provider admission. Groups point to a native uint32_t
 * array in the issuer. The kernel copies it before publishing the decision. */
struct tunix_remote_identity_vector {
    uint32_t version, size;
    uint64_t process, image;
    int32_t pid;
    uint32_t uid, gid, group_count;
    uint64_t groups;
    char name[33];
    uint8_t reserved[7];
};

#ifdef __cplusplus
static_assert(sizeof(tunix_remote_identity_vector) == 88);
extern "C" {
#endif
/** Fork with the normal libc fork hooks and an explicit one-use handoff. */
int tunix_remote_fork(unsigned operation);
#ifdef __cplusplus
}
#endif

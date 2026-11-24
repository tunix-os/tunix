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

enum tunix_cap_operation { TU_CAP_PUBLISH, TU_CAP_DISABLE, TU_CAP_RUN, TU_CAP_STATUS };

#define TU_CAP_COMPAT_VIEW 1u
#define TU_CAP_PROFILE_SCOPE (-3) /* TU_NS_COMPAT: use the process-bound compatibility grant. */

#define TU_CAP_REMOTE_AUTH 2u /* Scoped password checks at the signed account service. */

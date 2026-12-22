// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** @file
 * Voluntary, process-wide reductions in authority. An allowed bit only
 * retains an existing route. It cannot create credentials or FD rights.
 * Descriptor operations continue under the rights of the delegated object.
 * @see [Process confinement](confinement.md)
 */
enum { TU_CONFINEMENT = 595, TU_CONFINEMENT_VERSION = 1 };

enum tunix_confinement_operation {
    TU_CONFINEMENT_GET = 0,
    TU_CONFINEMENT_LIMIT = 1,
    TU_CONFINEMENT_SPAWN = 2,
    TU_CONFINEMENT_SPAWN_LIMITED = 3,
};

#define TU_ALLOW_PATHS (UINT64_C(1) << 0) /**< Ambient paths in the current mount view. */
#define TU_ALLOW_LOCAL_NAMES                                                                       \
    (UINT64_C(1) << 1)                        /**< Unix pathname bind/connect, also needs paths. */
#define TU_ALLOW_NAMED_IPC (UINT64_C(1) << 2) /**< POSIX named and System V IPC. */
#define TU_ALLOW_NETWORK (UINT64_C(1) << 3)   /**< Create sockets on the inherited network. */
#define TU_ALLOW_RESOLVE (UINT64_C(1) << 4)   /**< Submit DNS requests on that context. */
#define TU_ALLOW_SERVICES (UINT64_C(1) << 5)  /**< Private service scopes and discovery. */
#define TU_ALLOW_RENDER (UINT64_C(1) << 6)    /**< Acquire a render client connection. */
#define TU_ALLOW_CHILDREN (UINT64_C(1) << 7)  /**< Create child processes. Threads stay local. */
#define TU_ALLOW_EXEC (UINT64_C(1) << 8)      /**< Replace an image without credential gains. */
#define TU_ALLOW_JIT (UINT64_C(1) << 9)       /**< Preserve existing one-way JIT eligibility. */
#define TU_ALLOW_SEND_FDS (UINT64_C(1) << 10) /**< Send ancillary descriptors. */
#define TU_ALLOW_RECEIVE_FDS (UINT64_C(1) << 11) /**< Install ancillary descriptors. */
/** Modify by ambient path. Also requires TU_ALLOW_PATHS. Explicit directory
 * capabilities retain their own rights, subject to confined traversal. */
#define TU_ALLOW_MUTATE_PATHS (UINT64_C(1) << 12)
/** Signal one direct confined child by positive PID. Signal permissions
 * and capability mode still apply. No group or other thread targeting. */
#define TU_ALLOW_SIGNAL_CHILDREN (UINT64_C(1) << 13)
/** List processes in the worker's private domain. Never selects the host. */
#define TU_ALLOW_DOMAIN_INFO (UINT64_C(1) << 14)
#define TU_ALLOW_ALL ((UINT64_C(1) << 15) - 1)

struct tunix_confinement {
    uint32_t version, size;
    uint64_t allowed;    /**< Retained operations. Additional policy checks still apply. */
    uint32_t active;     /**< A ceiling applies, including when all optional bits remain. */
    uint32_t capability; /**< The separate legacy capability mode is active. */
    uint64_t domain;     /**< Process isolation domain, zero outside a private domain. */
};

struct tunix_worker_fd {
    int32_t source, target; /**< Target is an exact slot in a new, empty table. */
    uint64_t rights;        /**< Subset of the source rights, including zero if desired. */
};

/** A read-only shared library. The worker may load exactly this object at this
 * absolute name. No pathname lookup is needed after launch. */
struct tunix_worker_library {
    const char* path;
    int32_t source; /**< O_TUNIX_IMAGE_SOURCE descriptor. */
    uint32_t reserved;
};

/** Use a directory in the caller's visible tree for / and the initial working
 * directory. Includes descendant mounts and their restrictions. Requires PATHS
 * and full FD rights except mutation rights for a read-only ambient view. */
#define TU_WORKER_ROOT_FD (1u << 0)

struct tunix_worker {
    uint32_t version, size;
    uint64_t allowed;
    int32_t executable;  /**< O_EXEC descriptor of a native ELF image. */
    int32_t interpreter; /**< O_EXEC interpreter, -1 for a static image. */
    int32_t mounts;      /**< -1 for current, a COPY+JOIN namespace, or a directory with ROOT_FD. */
    uint32_t flags;      /**< Zero or TU_WORKER_ROOT_FD. */
    char* const* argv;
    char* const* environment; /**< NULL for an empty environment. */
    const struct tunix_worker_fd* descriptors;
    uint64_t descriptor_count;
    const struct tunix_worker_library* libraries;
    uint64_t library_count;
    /** Optional private uname/gethostname label (1-64 printable ASCII bytes,
     * no spaces). NULL inherits the supervisor's label. Never an identity. */
    const char* hostname;
};

#ifdef __cplusplus
extern "C" {
#endif

/** Snapshot the current process ceiling. The kernel supplies all fields.
 * Returns zero or -1 with errno. */
int tunix_confinement_get(struct tunix_confinement*);

/** Irreversible across fork and exec. Even TU_ALLOW_ALL forces no new
 * privileges and drops machine, account, driver and supervisor authority.
 * Call before starting threads with an exclusively owned VM and file table.
 * Existing object references and completed code publications remain live.
 * Returns -1 with EINVAL for unknown bits, EBUSY for shared state or
 * EPERM for amplification or incompatible roles. */
int tunix_confine(uint64_t allowed);

/** Start a worker with a new session, isolated mount topology, private IPC
 * and an irreversible ceiling installed before the ELF entry point. No
 * implicit descriptors, handlers, address space, environment or grants.
 * Returns a waitable PID or -1 with errno, with nothing runnable on failure.
 * An already confined parent needs CHILDREN and EXEC. */
int tunix_worker_spawn(const struct tunix_worker* request);

#ifdef __cplusplus
}
#endif

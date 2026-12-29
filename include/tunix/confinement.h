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
/** Native output and playback inventory only. Stream setup also requires
 * TU_ALLOW_RECEIVE_FDS. Never permits recording, control or device grants. */
#define TU_ALLOW_PLAYBACK (UINT64_C(1) << 15)
#define TU_ALLOW_ALL ((UINT64_C(1) << 16) - 1)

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
 * absolute name. No pathname lookup is needed after launch. The source needs
 * transfer, read, stat and read-mapping rights. Linux also requires seek for
 * independent file positions on repeated opens. */
struct tunix_worker_library {
    const char* path;
    int32_t source; /**< O_TUNIX_IMAGE_SOURCE descriptor. */
    uint32_t reserved;
};

/** Use a directory in the caller's visible tree for / and the initial working
 * directory. Includes descendant mounts and their restrictions. Requires PATHS
 * and full FD rights except mutation rights for a read-only ambient view. */
#define TU_WORKER_ROOT_FD (1u << 0)

/** Request the confined Linux x86-64 syscall and startup ABI. Only a static
 * SHSTK-declaring image or an explicit interpreter and library set are
 * supported. PATHS requires a private ROOT_FD. EXEC only selects programs
 * from the worker's immutable catalog. Never inferred by ordinary exec.
 * @see @ref linux_abi "Confined Linux workers"
 */
#define TU_WORKER_LINUX_X86_64 (1u << 1)

/** Permit termios and window-size changes on the exact PTY slave explicitly
 * delegated as stdin. Only an unconfined launcher with IOCTL rights can opt
 * in. No physical terminal, master or session/foreground control is granted. */
#define TU_WORKER_LINUX_TERMINAL (1u << 2)

/** Private /dev with null, zero, random sources and local fd aliases.
 * /dev/fd duplicates current slots with attenuated rights. No host devfs. */
#define TU_WORKER_DEVICES (1u << 3)
#define TU_WORKER_LINUX_DEVICES TU_WORKER_DEVICES

/** Linux qualification v1. Requires a non-root worker, a declared program
 * and interpreter, and no writable host tree. An exact, administrator-approved dependency set
 * may include unmarked DSOs. Hardware SHSTK remains active and locked.
 * @see @ref linux_abi "Confined Linux workers"
 */
#define TU_WORKER_LINUX_QUALIFIED (1u << 4)

/** Give the worker private pageable /tmp, with no backing in the caller's
 * filesystem. With TU_ALLOW_NAMED_IPC, also provide a separate /dev/shm.
 * Requires DEVICES, PATHS and MUTATE_PATHS. Follows worker fork/exec.
 * Mounts are nodev, nosuid and noexec. Last view drops all remaining names. */
#define TU_WORKER_SCRATCH (1u << 5)
#define TU_WORKER_LINUX_SCRATCH TU_WORKER_SCRATCH

/** Native worker with a read-only root and explicit projections. Use
 * tunix_worker_view, ROOT_FD and an absolute program name. The executable,
 * interpreter and named image sources are the complete load authority.
 * No EXEC or ambient local socket grants. Optional DEVICES and SCRATCH
 * supply private resources without mounting the supervisor's /dev or /tmp. */
#define TU_WORKER_PRIVATE_VIEW (1u << 6)

struct tunix_worker {
    uint32_t version, size;
    uint64_t allowed;
    int32_t executable;  /**< O_EXEC descriptor of the requested ELF image. */
    int32_t interpreter; /**< O_EXEC interpreter, -1 for a static-only launch. */
    int32_t mounts;      /**< -1 for current, a COPY+JOIN namespace, or a directory with ROOT_FD. */
    uint32_t flags;      /**< Zero or TU_WORKER_* options. */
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

/** Additional programs use this value in tunix_worker_library.reserved.
 * The source must be transferable O_EXEC. Each exec rechecks ELF admission.
 * A dynamic image uses the original interpreter. A static image in the same
 * catalog skips it and receives AT_BASE zero. No lookup in writable data. */
#define TU_WORKER_LINUX_PROGRAM 1u

/** Project a directory into the private worker root at an existing absolute
 * directory. No hidden backing directories, devices or new executable rights.
 * The source FD must have the same rights as a corresponding ROOT_FD. */
struct tunix_worker_directory {
    const char* target;
    int32_t source;
    uint32_t flags; /**< Zero for read-only or TU_WORKER_WRITABLE. */
};

#define TU_WORKER_WRITABLE 1u
/** Require a live, authorized compatibility-provider root as the source.
 * The destination is immutable and acquires no provider-management rights. */
#define TU_WORKER_COMPAT_VIEW 2u

/** Bind a worker's exact absolute AF_UNIX connect name to the current
 * socket inode in the supervisor's namespace. No directory access or
 * ability to bind the name. Replacing a closed server needs a new grant.
 */
struct tunix_worker_socket {
    const char* target;
    const char* source;
};

/** Extended native PRIVATE_VIEW or Linux launch. Set base.size to
 * sizeof(tunix_worker_view) and pass &base. The kernel snapshots inputs
 * before publication. The runtime tree stays read-only even when a writable
 * directory is explicitly projected. The original Linux v1 struct tag is
 * retained for source compatibility. */
typedef struct tunix_linux_worker {
    struct tunix_worker base;
    const char* program; /**< Absolute guest name of base.executable, required for exec. */
    const struct tunix_worker_directory* directories;
    uint64_t directory_count;
    const struct tunix_worker_socket* sockets;
    uint64_t socket_count;
    /** Absolute guest path resolved after the private mounts are complete.
     * NULL starts at the worker root. No supervisor cwd crosses this boundary. */
    const char* working_directory;
} tunix_worker_view;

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

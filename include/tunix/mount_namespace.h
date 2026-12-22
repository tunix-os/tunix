// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Process-wide filesystem view capabilities.
 * Handles grant inspect/copy/join, not arbitrary mount management. Entry requires
 * one actual task and preserves credentials and existing FD authority. Confined
 * callers cannot use create/entry to regain ambient pathname authority.
 * Wrappers return -1 with errno on failure. Close newly returned handles normally.
 * @see [Namespace ownership and entry](mount-namespaces.md)
 * @see [Native service author guide](native-services.md)
 */
#pragma once
#include <stdint.h>

/* Native descriptor authority. These operations are not POSIX mount APIs.
 * A handle captures namespace/root/cwd, not credentials or a filesystem copy.
 * Normal FD duplication preserves rights; NARROW creates a smaller capability.
 * Handles are mandatory CLOEXEC; the selected namespace itself survives exec.
 */
enum tunix_namespace_operation {
    TU_NS_OPEN = 0,
    TU_NS_CLONE = 1,
    TU_NS_ENTER = 2,
    TU_NS_QUERY = 3,
    TU_NS_NARROW = 4,
    TU_NS_COMPAT = 5
};

enum {
    TU_NS_CURRENT = -1,
    TU_NS_INSPECT = 1,
    TU_NS_COPY = 2,
    TU_NS_JOIN = 4,
    TU_NS_RIGHTS = 7,
    TU_NS_ISOLATE = 1
};

/** Query output; the identity is informational and cannot substitute for a handle. */
struct tunix_namespace_info {
    uint32_t version, bytes;
    uint64_t identity;
    uint32_t rights, reserved; ///< Inspect/copy/join mask plus reserved output.
};

#ifdef __cplusplus
extern "C" {
#endif
/** Return a CLOEXEC handle capturing the current namespace/root/cwd. */
int tunix_namespace_open(unsigned rights);
/** Copy attachment topology; file backing is shared. TU_NS_CURRENT selects this process. */
int tunix_namespace_clone(int source, unsigned flags);
/** Enter with join authority; live siblings cause EBUSY, not a partial switch. */
int tunix_namespace_enter(int handle);
int tunix_namespace_query(int handle, struct tunix_namespace_info*);
/** Return an attenuated handle without broadening its outer descriptor rights. */
int tunix_namespace_narrow(int handle, unsigned rights);
#ifdef __cplusplus
}
#endif

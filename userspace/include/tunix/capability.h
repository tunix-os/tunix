// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Descriptor and ambient-authority controls for native applications.
 * Rights queries report authority, not liveness or successful future I/O. Limits
 * only narrow rights; they do not revoke duplicates, mappings or in-flight work.
 * These wrappers return -1 with errno on failure.
 * @see [Native service author guide](native-services.md)
 * @see [IPC authority](ipc.md)
 */
#pragma once
#include <tunix/abi.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Native, additive descriptor restrictions. These do not restrict global path
 * access or revoke admitted operations, duplicates, or existing mappings. */
/** Snapshot this descriptor's current rights into caller storage. */
int tunix_fd_rights_get(int fd, uint64_t* rights);
/** Intersect policy by requesting a subset; attempts to amplify authority fail. */
int tunix_fd_rights_limit(int fd, uint64_t rights);
/** Enter irreversible capability mode; existing delegated handles remain usable. */
int tunix_cap_enter(void);
/** Query confinement without changing it; mode is observation, not a capability. */
int tunix_cap_getmode(uint32_t* mode);
/** Read the caller's device-rights ceiling; this does not acquire a device. */
int tunix_device_rights_get(uint64_t* rights);
/** Narrow the device-rights ceiling; hardware grants still need their own admission. */
int tunix_device_rights_limit(uint64_t rights);

#ifdef __cplusplus
}
#endif

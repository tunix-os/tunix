// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Private IPC setup and scoped endpoint discovery.
 * Scope descriptors convey lookup/publication rights independently of pathnames.
 * Keep endpoint ownership explicit and close inherited handles that should not
 * prolong peer lifetime. Returns are descriptors/status, or -1 with errno.
 * @see [Native service author guide](native-services.md)
 * @see [Transport and rights contracts](ipc.md)
 */
#pragma once
#include <stddef.h>
#include <tunix/abi.h>
#ifdef __cplusplus
extern "C" {
#endif
/** Native bidirectional record transport. Record size follows the send
 * budget, including framing. A short receive does not consume the record. */
int tunix_channel_pair(int descriptors[2], int flags);
/** Fixed-size, page-aligned shared storage. No executable mappings. */
int tunix_shm_create(size_t bytes, int flags);
int tunix_shm_add_seals(int descriptor, unsigned seals);
int tunix_shm_get_seals(int descriptor);
/** Create a private discovery scope; explicitly delegate handles to participants. */
int tunix_service_scope(int flags);
/** Publish a listener using authority in the supplied scope. Names have 1 to
 * NAME_MAX bytes and contain no slash. A positive backlog is clamped by
 * net.core.somaxconn and its entries allocate on connection. */
int tunix_service_listen(int scope, const char* name, int type, unsigned backlog);
/** Connect through this exact scope; a same-named endpoint elsewhere is unrelated. */
int tunix_service_connect(int scope, const char* name, int flags);
/** Accept a connection; the resulting transport is separately owned from the listener. */
int tunix_service_accept(int listener, int flags);
#ifdef __cplusplus
}
#endif

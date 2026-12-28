// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Render discovery and serialized control exchanges for userspace clients.
 * @see @ref render_contract
 */
#pragma once
#include <stddef.h>
#include <tunix/render_provider.h>

#ifdef __cplusplus
extern "C" {
#endif
/** Temporarily select an exact render incarnation for synchronous EGL setup
 * on the calling thread. Restore the returned selection when setup returns.
 * Zero requests normal standalone render discovery. */
uint64_t tunix_render_select(uint64_t provider);
uint64_t tunix_render_selected(void);

/** Open and identify a provider. Pass an exact incarnation and zero cursor
 * for an output-bound screen. For standalone enumeration pass zero and the
 * last provider seen (zero to start). Unversioned endpoints are skipped on
 * a walk. Setup may block. Returns a close-on-exec, nonblocking FD with
 * request 1 completed, or -1 with errno. ENODEV ends the walk. */
int tunix_render_connect(uint64_t exact, uint64_t after, struct tunix_render_provider* result);

/** Send one common-sized control packet, optionally with a borrowed FD,
 * and receive the matching completion. Serialize on this connection. Pass
 * output only for operations returning an owned FD on success. Returns zero
 * for a complete exchange, including reply->error. On -1 close the stream,
 * since the outcome may be unknown. Never replay a mutation. */
int tunix_render_exchange(int fd, const void* packet, size_t size, int input,
                          struct tunix_render_completion* reply, int* output);
#ifdef __cplusplus
}
#endif

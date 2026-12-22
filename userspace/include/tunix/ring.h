// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <sys/socket.h>
#ifdef __cplusplus
extern "C" {
#endif
/* One producer and one consumer per ring, including close operations. Storage
 * must be shared, 64-byte aligned and remain mapped until both sides quiesce.
 * Keep each process's view private. Capacity must be a power of two and record
 * lengths must fit in 32 bits. The total layout must fit in size_t. Geometry
 * is supplied by trusted agreement, never loaded from writable peer memory.
 * Records are nonempty. */
typedef struct tunix_ring {
    void* storage;
    size_t capacity, payload, stride;
} tunix_ring;

size_t tunix_ring_bytes(size_t capacity, size_t payload);
/* Initialize once before publishing storage. Attach does not reset the ring. */
int tunix_ring_init(tunix_ring*, void* storage, size_t bytes, size_t capacity, size_t payload);
int tunix_ring_attach(tunix_ring*, void* storage, size_t bytes, size_t capacity, size_t payload);
/* DONTWAIT is the only flag. Deadline, when present, is absolute monotonic.
 * Returns transferred length, zero for drained producer closure, or -1/errno.
 * EMSGSIZE leaves a record queued. No SIGPIPE is generated. */
ssize_t tunix_ring_send(tunix_ring*, const void*, size_t, int flags, const struct timespec*);
ssize_t tunix_ring_receive(tunix_ring*, void*, size_t, int flags, const struct timespec*);
int tunix_ring_close(tunix_ring*, int producer);
#ifdef __cplusplus
}
#endif

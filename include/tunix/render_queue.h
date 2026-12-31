// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Optional, process-bound render submission and completion queues.
 * @see @ref render_contract
 */
#pragma once
#include <stddef.h>
#include <tunix/render.h>

/** First cache line of each direction, followed by capacity records.
 * The client owns the request array and the driver owns the completion
 * array. Each writer publishes its tail and acknowledges the opposite
 * array in consumed. Only the owner may write a cursor. Armed asks for a
 * poll notification on publication, never for a device interrupt. */
struct tunix_render_cursor {
    uint64_t published, consumed;
    uint32_t armed;
    uint32_t reserved[11];
};

/** Read-only, kernel-owned. Only an active pair can transfer records.
 * local maps RW, peer maps RO. Both start with tunix_render_cursor.
 * Closing a binding leaves inert mappings at the same addresses. */
struct tunix_render_queue_view {
    uint32_t state, capacity; ///< Power of two, in records per direction.
    uint64_t identity;
    uintptr_t local, peer;
};

enum { TU_RENDER_QUEUE_CLOSED = 0, TU_RENDER_QUEUE_OFFERED, TU_RENDER_QUEUE_ACTIVE };

/** Private cursor state. Serialize all operations (including socket control)
 * on the same context. Do not share across processes or retain after close. */
struct tunix_render_queue {
    const struct tunix_render_queue_view* view;
    struct tunix_render_cursor* local;
    const struct tunix_render_cursor* peer;
    uint64_t identity;       ///< Local wake key. Never use the peer's identity to kick.
    uint64_t sent, received; ///< Own publication and response counts, in records.
    uint64_t sequence;       ///< Last sequence submitted through this queue.
    uint32_t capacity;       ///< Published records and outstanding responses share this limit.
    int fd;
};

#ifdef __cplusplus
static_assert(sizeof(tunix_render_cursor) == 64);
extern "C" {
#endif

/** Notify an armed peer by local binding identity. Used internally by
 * libc and the driver SDK. Returns 0, or -1 with errno if revoked. */
int tunix_render_queue_kick(uint64_t identity);

/** Negotiate at a drained boundary on a TU_RENDER_QUEUES context. Pass
 * the last issued sequence by reference and the minimum desired record
 * count (zero for the smallest page-backed queue). Returns 1 on success,
 * 0 on a clean refusal (continue on the socket), -1 on loss (close fd).
 * The sequence may advance on refusal. Closing fd retires the pair.
 * Call in thread context. Enrollment can allocate, map memory and block. */
int tunix_render_queue_open(struct tunix_render_queue*, int fd, uint64_t* sequence,
                            uint32_t minimum);

/** Release a drained queue without closing its socket. The next open can
 * request a different size. Returns 0 on success, -1 with errno on failure.
 * EBUSY means reap completions first. Otherwise close the connection. */
int tunix_render_queue_close(struct tunix_render_queue*, uint64_t* sequence);

/** Submit count consecutive, common-sized packets without FDs. The backend
 * defines eligible operations. Keep referenced payloads stable through the
 * corresponding response (or longer if the operation requires a GPU fence).
 * Returns 0, or -1 with errno. EAGAIN consumes no records. A transport loss
 * after publication has an unknown outcome and must never be replayed. */
int tunix_render_queue_submit(struct tunix_render_queue*, const void* packets, size_t count);

/** Reap the oldest admission result, independent of actual GPU retirement.
 * Return 0 for an exact completion (including a driver error), -1 with
 * errno otherwise. Nonblocking mode returns EAGAIN while pending. On a
 * progress timeout or protocol loss discard the context, never replay. */
int tunix_render_queue_receive(struct tunix_render_queue*, struct tunix_render_completion*,
                               int nonblocking);
#ifdef __cplusplus
}
#endif

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** Socket-specific poll/epoll interest. Stream read-half shutdown is
 * reported only on request and can coexist with unread data. */
#define TU_POLLRDHUP 0x2000

/** SOL_SOCKET query for the listening state of a pathname Unix socket. */
#define TU_SO_ACCEPTCONN 30

/** Opt a pathname AF_UNIX stream listener into direct data transfer on
 * future connections. Pass int 0 or 1 before listen. Both endpoints keep
 * ordinary file descriptors. Anonymous stream pairs offer this by default.
 * Set to 0 before either end enrolls to select kernel queues for the pair. */
#define TU_SO_DIRECT_IO 0x545501
/** Read a tunix_unix_stream_info snapshot on a connected stream. */
#define TU_SO_STREAM_INFO 0x545502

/** Diagnostic counters for the calling endpoint. Call and byte counts
 * come from its writable page, never use them as authorization or billing.
 * Queue sizes are bytes. Streams with no offer report zeroes. Retired
 * endpoints may retain counters after eligibility ends. */
struct tunix_unix_stream_info {
    uint32_t eligible, active;
    uint64_t send_calls, receive_calls, sent, received, kicks;
    uint64_t send_window, receive_window;
};

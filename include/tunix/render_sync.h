// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** A point names submitted content on a single provider incarnation.
 * Both fields zero mean no dependency. Never compare different contexts. */
struct tunix_render_point {
    uint64_t context, sequence;
};

/** Written with release ordering. UINT64_MAX indicates loss. The client
 * reads with acquire ordering. The driver never trusts this mapping.
 * With event notification negotiated, a serialized waiter publishes its
 * target in wake_at, then rechecks completed before sleeping on that word.
 * Both publication/recheck pairs use sequential consistency. Zero disarms.
 * Only a hint to wake this stream, never evidence of GPU retirement. */
struct tunix_render_status {
    uint64_t completed;
    uint64_t wake_at;
    uint64_t reserved[6];
};

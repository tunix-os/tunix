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
 * reads with acquire ordering. The driver never trusts this mapping. */
struct tunix_render_status {
    uint64_t completed;
    uint64_t reserved[7];
};

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

#define TU_LOG_VERSION 1
#define TU_LOG_COMPONENT_BYTES 32
#define TU_LOG_TEXT_BYTES 384

enum { TU_LOG_FOLLOW = 1, TU_LOG_NONBLOCK = 2, TU_LOG_BOOT_TRACE = 4 };
enum { TU_LOG_TIMESTAMP = 1, TU_LOG_TRUNCATED = 2, TU_LOG_LOSS = 4, TU_LOG_EARLY = 8 };

// Fixed native read record. Read buffers must hold at least one complete record.
// Ring IDs are separate from CPU IDs: ring 0 holds shared early-boot messages.
struct tunix_log_record {
    uint32_t version, bytes, ring, cpu;
    uint64_t sequence, timestamp_ns, lost;
    uint32_t flags, level;
    uint16_t component_bytes, text_bytes;
    uint32_t reserved;
    char component[TU_LOG_COMPONENT_BYTES];
    char text[TU_LOG_TEXT_BYTES];
};
#ifdef __cplusplus
extern "C" {
#endif
/* TU_LOG_BOOT_TRACE is a byte stream available to signed survey init. Other
 * opens return structured log records with the usual privilege checks. */
int tunix_log_open(unsigned flags);
#ifdef __cplusplus
}
#endif

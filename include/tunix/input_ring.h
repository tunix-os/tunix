// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#define TU_INPUT_RING_CAPACITY 128
enum { TU_INPUT_TEXT = 0, TU_INPUT_VT_SELECT = 1 };
/* A VT_SELECT byte is an absolute index or one of these relative actions. */
enum { TU_INPUT_VT_PREVIOUS = 254, TU_INPUT_VT_NEXT = 255 };

struct tunix_input_ring_control {
    uint32_t open, version;
    uint64_t identity;
};

struct tunix_input_ring_record {
    uint32_t kind, bytes;
    uint8_t data[8];
};

struct tunix_input_ring_producer {
    uint32_t tail, lost;
    struct tunix_input_ring_record records[TU_INPUT_RING_CAPACITY];
    uint32_t wake_capable; /* Appended after v1 records. */
    uint64_t trace_ids[TU_INPUT_RING_CAPACITY]; /* Used only in scheduler profiling images. */
};

struct tunix_input_ring_consumer {
    uint32_t head, owner_armed;
};

struct tunix_input_ring_attachment {
    uint64_t control, producer, consumer;
};

/* CONNECT maps one private, process-bound service link. Only the signed input
 * role writes Producer; only the signed terminal role writes Consumer; neither
 * can write Control. Fork receives closed mappings. Peer exit/exec closes both
 * aliases permanently; reconnection requires fresh enrollment. */
#ifdef __cplusplus
static_assert(sizeof(tunix_input_ring_producer) <= 4096);
#endif

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
/* Interface indices are opaque and may be sparse. Enumerate with the returned cursor. */

/* Only the controlled signed input role can consume USB reports. Handles name
 * one interface generation, never MMIO, DMA or controller authority. Report operations
 * are nonblocking; NEXT returns -1 with errno=EAGAIN when the queue is empty. */
enum tunix_input_operation {
    TU_INPUT_BIND,
    TU_INPUT_ENUMERATE,
    TU_INPUT_DESCRIBE,
    TU_INPUT_NEXT,
    TU_INPUT_OUTPUT,
    TU_INPUT_OUTPUT_RESULT,
    TU_INPUT_CONNECT,
    TU_INPUT_STATUS,
    TU_INPUT_OBSERVE,
    TU_INPUT_WAIT,
    TU_INPUT_KICK_TERMINAL,
    TU_INPUT_TRACE_PUBLISH, TU_INPUT_TRACE_CONSUME, /* Profiling scalar sequence. */
    TU_INPUT_NEXT_BUFFERED, TU_INPUT_OUTPUT_BUFFERED, TU_INPUT_OUTPUT_RESULT_BUFFERED,
    TU_INPUT_WAIT_LATENCY_SENSITIVE = 18, /* Signed input owner, physical report wakes only. */
    TU_INPUT_TRACE_SEAT_SEND = 19 /* Diagnostic sequence before sending a seat batch. */
};

enum tunix_input_event_kind {
    TU_INPUT_ATTACHED,
    TU_INPUT_REPORT,
    TU_INPUT_DETACHED,
    TU_INPUT_LOST
};

/* Observe before scanning reports, peer state and LED completions. WAIT
 * returns when the sequence changes or the absolute monotonic deadline passes. */
struct tunix_input_wait {
    uint64_t sequence, deadline_ns;
};

struct tunix_input_handle {
    uint32_t index, reserved;
    uint64_t generation;
};

struct tunix_input_description {
    struct tunix_input_handle handle;
    uint32_t cursor, reserved;
    uint8_t number, subclass, protocol, endpoint;
    uint16_t report_bytes, packet_bytes; /* Descriptor length and maximum delivered report bytes. */
    uint8_t descriptor[4096];
};

struct tunix_input_event {
    struct tunix_input_handle handle;
    uint64_t sequence;
    uint32_t kind, bytes;
    uint8_t data[1024];
};

/* Caller supplies data_address and capacity. EMSGSIZE returns the required
 * byte count and leaves the event queued. The buffer is written only on a
 * successful fetch of a nonempty report. */
struct tunix_input_event_buffer {
    uint64_t data_address;
    uint32_t capacity, reserved;
    struct tunix_input_handle handle;
    uint64_t sequence;
    uint32_t kind, bytes;
};

struct tunix_input_output {
    struct tunix_input_handle handle;
    uint64_t ticket;
    int32_t result;
    uint16_t bytes;
    uint8_t report_id, reserved;
    uint8_t data[1024];
};

/* The kernel copies outgoing report bytes before publishing the ticket. The
 * control/interrupt worker owns this copy until the request is retired. */
struct tunix_input_output_buffer {
    struct tunix_input_handle handle;
    uint64_t ticket, data_address;
    int32_t result;
    uint16_t bytes;
    uint8_t report_id, reserved;
};
#ifdef __cplusplus
extern "C" {
#endif
long tunix_input_service(unsigned operation, void* message);
#ifdef __cplusplus
}
#endif

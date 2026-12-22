// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/terminal_service.h>
#include <tunix/service_io.h>

/* Mapped separately: only the kernel writes Control. A service response must
 * never supply pointers that libc treats as addresses in the application. */
typedef struct tunix_service_control_page tunix_terminal_control_page;

struct tunix_terminal_request_page {
    uint32_t busy, sequence, operation, size;
    uint64_t token;
    uint32_t argument;
    union {
        uint32_t reserved;     // Zero in polling clients.
        uint32_t wake_capable; // Client uses binding WAIT to wake a parked PTY owner.
    };
    uint8_t data[TU_TERMINAL_TRANSFER];
};

struct tunix_terminal_response_page {
    uint32_t sequence, size;
    int64_t result;
    uint64_t token;
    uint32_t argument;
    union {
        uint32_t reserved;    // Zero for a polling client.
        uint32_t owner_armed; // Skip the spin phase and notify the parked owner.
    };
    uint8_t data[TU_TERMINAL_TRANSFER];
};

struct tunix_terminal_attachment {
    uint64_t control, request, response;
};

#ifdef __cplusplus
static_assert(sizeof(tunix_terminal_control_page) <= 4096);
static_assert(sizeof(tunix_terminal_request_page) <= 4096);
static_assert(sizeof(tunix_terminal_response_page) <= 4096);
#endif

struct tunix_terminal_direct_stats {
    uint64_t requests, completed, waits, copy_faults;
    uint64_t read_deliveries, read_cancellations;
};
#ifdef __cplusplus
extern "C" {
#endif
/* Nonzero instrumentation only in self-test builds; no transport authority. */
void tunix_terminal_direct_statistics(struct tunix_terminal_direct_stats*);
#ifdef __cplusplus
}
#endif

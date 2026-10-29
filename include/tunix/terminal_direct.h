#pragma once
#include <tunix/terminal_service.h>

/* Mapped separately: only the kernel writes Control. A service response must
 * never supply pointers that libc treats as addresses in the application. */
struct tunix_terminal_control_page {
    uint32_t open, waiter;
    uint64_t identity, request_address, response_address;
    uint32_t descriptor, rights, flags, reserved;
};

struct tunix_terminal_request_page {
    uint32_t busy, sequence, operation, size;
    uint64_t token;
    uint32_t argument, reserved;
    uint8_t data[TU_TERMINAL_TRANSFER];
};

struct tunix_terminal_response_page {
    uint32_t sequence, size;
    int64_t result;
    uint64_t token;
    uint32_t argument, reserved;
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

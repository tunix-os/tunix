#pragma once
#include <tunix/abi.h>

/* Private signed-service transport. A request identity correlates one kernel
 * slot; it grants no authority outside the registered service incarnation. */
enum {
    TU_TERMINAL_BIND = 0,
    TU_TERMINAL_NEXT = 1,
    TU_TERMINAL_REPLY = 2,
    TU_TERMINAL_EMIT = 3,
    TU_TERMINAL_STATUS = 4,
    TU_TERMINAL_SIGNAL = 5,
    TU_TERMINAL_INPUT = 1,
    TU_TERMINAL_READ = 2,
    TU_TERMINAL_ACK = 3,
    TU_TERMINAL_WRITE = 4,
    TU_TERMINAL_GET = 5,
    TU_TERMINAL_SET = 6,
    TU_TERMINAL_FLUSH = 7,
    TU_TERMINAL_LOST = 8,
    TU_TERMINAL_RESET = 9,
    TU_TERMINAL_TRANSFER = 256
};

struct tunix_terminal_message {
    uint64_t id, token;
    int64_t result;
    uint32_t operation, size, argument, readable;
    struct tunix_termios settings;
    uint8_t data[TU_TERMINAL_TRANSFER];
};

#ifdef __cplusplus
static_assert(sizeof(tunix_terminal_message) == 336);
extern "C" {
#endif
long tunix_terminal_service(unsigned operation, struct tunix_terminal_message* message);
#ifdef __cplusplus
}
#endif

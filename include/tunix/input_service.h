#pragma once
#include <stdint.h>
#define TU_INPUT_MAX_INTERFACES 65

/* Only the controlled signed input role can consume USB reports. Handles name
 * one interface generation, never MMIO, DMA or controller authority. All calls
 * are bounded/nonblocking; NEXT returns -1 with errno=EAGAIN when the queue is empty. */
enum tunix_input_operation {
    TU_INPUT_BIND,
    TU_INPUT_ENUMERATE,
    TU_INPUT_DESCRIBE,
    TU_INPUT_NEXT,
    TU_INPUT_OUTPUT,
    TU_INPUT_OUTPUT_RESULT,
    TU_INPUT_CONNECT,
    TU_INPUT_STATUS
};

enum tunix_input_event_kind {
    TU_INPUT_ATTACHED,
    TU_INPUT_REPORT,
    TU_INPUT_DETACHED,
    TU_INPUT_LOST
};

struct tunix_input_handle {
    uint32_t index, reserved;
    uint64_t generation;
};

struct tunix_input_description {
    struct tunix_input_handle handle;
    uint32_t cursor, reserved;
    uint8_t number, subclass, protocol, endpoint;
    uint16_t report_bytes, packet_bytes;
    uint8_t descriptor[4096];
};

struct tunix_input_event {
    struct tunix_input_handle handle;
    uint64_t sequence;
    uint32_t kind, bytes;
    uint8_t data[1024];
};

struct tunix_input_output {
    struct tunix_input_handle handle;
    uint64_t ticket;
    int32_t result;
    uint16_t bytes;
    uint8_t report_id, reserved;
    uint8_t data[1024];
};
#ifdef __cplusplus
extern "C" {
#endif
long tunix_input_service(unsigned operation, void* message);
#ifdef __cplusplus
}
#endif

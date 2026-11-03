#pragma once
#include <tunix/abi.h>
#include <tunix/service_io.h>

/* Bounded first-party echo fixture. OPEN requires an explicit controlled
 * connection directory. Neither an interface number nor a role ID is a grant. */
enum { TU_STREAM_BIND, TU_STREAM_NEXT, TU_STREAM_REPLY, TU_STREAM_OPEN, TU_STREAM_WAKE };

enum { TU_STREAM_READ = 1, TU_STREAM_ACK, TU_STREAM_WRITE, TU_STREAM_ATTACH, TU_STREAM_DETACH };

enum { TU_STREAM_TRANSFER = 256 };

struct tunix_stream_message {
    uint64_t id, token;
    int64_t result;
    uint32_t operation, size, argument, readable, writable, reserved;
    uint8_t data[TU_STREAM_TRANSFER];
};

struct tunix_stream_request_page {
    uint32_t busy, sequence, operation, size;
    uint64_t token;
    uint32_t argument, reserved;
    uint8_t data[TU_STREAM_TRANSFER];
};

struct tunix_stream_response_page {
    uint32_t sequence, size;
    int64_t result;
    uint64_t token;
    uint32_t argument, reserved;
    uint8_t data[TU_STREAM_TRANSFER];
};

struct tunix_stream_attachment {
    uint64_t control, request, response;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_stream_message) == 304);
extern "C" {
#endif
int tunix_stream_open(int connection_directory, unsigned flags);
long tunix_stream_service(unsigned operation, struct tunix_stream_message*);
#ifdef __cplusplus
}
#endif

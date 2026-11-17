#pragma once
#include "service_dispatch.hpp"
#include <sys/socket.h>

namespace tunix::dispatch {
/** Try the built-in socket transport. Fallback is permitted only before publication
 * or after a definitive no-effect response. Payload and metadata copies recover
 * faults and complete before the read offer is acknowledged. */
Result socket_message(int fd, msghdr* message, unsigned flags, bool sending,
                      socklen_t* address_length = nullptr, bool descriptor_io = false);
extern const Adapter socket_adapter;
void* socket_binding(int fd);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "service_dispatch.hpp"
#include <sys/socket.h>
#include <poll.h>

namespace tunix::dispatch {
/** Try the built-in socket transport. Fallback is permitted only before publication
 * or after a definitive no-effect response. Payload and metadata copies recover
 * faults and complete before the read offer is acknowledged. */
Result socket_message(int fd, msghdr* message, unsigned flags, bool sending,
                      socklen_t* address_length = nullptr, bool descriptor_io = false);
extern const Adapter socket_adapter;
extern const Adapter local_adapter;
Binding binding(int fd);
Binding cached_binding(int fd);
/// Cancellation point for blocking receives and input waits. Returns a raw syscall result.
long local_notify(unsigned operation, uint64_t identity);
/// Check a single cached stream. Only an infinite, unmasked POLLIN can park on its binding.
Result local_poll(pollfd* descriptor, bool immediate, bool infinite = false);
Result local_message(void* binding, msghdr* message, unsigned flags, bool sending);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace service::storage {
/** Controlled entry: FD3 publication, FD4 stop, FD5 readiness, FD6 a pinned
 * account-service connection directory. Init enrolls disk grants separately.
 * Workers own only control requests; issued data descriptors bypass this pool. */
int run(uint64_t incarnation);
}

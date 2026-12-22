// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "store.hpp"
#include "auth.hpp"
#include "protocol.hpp"
#include <tunix/login.h>

namespace service::users {
/** Entry for a kernel-controlled user provider. No path/UID/config arguments
 * come from an ordinary caller. All service threads use scheduler placement. */
int run(uint64_t incarnation);
}

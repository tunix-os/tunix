// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../../data/driver-sdk/include/tunix/driver/control_packet.hpp"

namespace service::control {
// Retain the receive storage of existing service control packets. SDK users
// specify their own wire contract, independently of this compatibility alias.
using Received = Attachments<4>;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::user {
struct Process;
}

namespace kernel::usb::service {
// Caller holds the process image guard. No operation waits for hardware.
long control(unsigned, uintptr_t);
void retire(user::Process&);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::user {
struct Process;
}

namespace kernel::usb::input_link {
long enroll(user::Process&, uintptr_t output);
void retire(user::Process&);
bool online();
}

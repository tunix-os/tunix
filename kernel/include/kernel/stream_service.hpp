// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/service_bindings.hpp>

namespace kernel::stream_service {
extern service_binding::Pool bindings;
long control(unsigned operation, uintptr_t message, uint64_t scope);
void retire(user::Process&);
}

#pragma once

#include <stdint.h>

namespace kernel::user { struct Process; }

namespace kernel::usb::seat {
// The caller pins the target process and excludes replacement of its image.
long prepare(user::Process& controller, user::Process& compositor);
long activate(user::Process& controller, user::Process& compositor);
long set_idle(user::Process& controller, bool text);
long take(user::Process& input, uintptr_t request);
long request_switch();
uint64_t display_grant(const user::Process& controller, const user::Process& compositor);
bool current_display_grant(uint64_t);
void retire(user::Process&);
}

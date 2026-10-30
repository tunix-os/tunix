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

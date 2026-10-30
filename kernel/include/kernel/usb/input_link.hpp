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

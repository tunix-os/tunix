#pragma once

#include <stdint.h>

namespace kernel::vfs { struct File; }
namespace kernel::user { struct Process; }

namespace kernel::usb::seat {
/** Tie the policy conversation to both images, including while text is active. */
long watch_login(user::Process& controller, user::Process& compositor, vfs::File& channel);
void end_login(user::Process& controller, vfs::File& channel);
// The caller pins the target process and excludes replacement of its image.
long prepare(user::Process& controller, user::Process& compositor, bool session_bound, bool prelogin);
/** Cold path after a credential, VT or job-control change. */
void revalidate_login(int32_t changed_process = 0);
long activate(user::Process& controller, user::Process& compositor);
long set_idle(user::Process& controller, bool text);
long take(user::Process& input, uintptr_t request);
long request_switch();
uint64_t display_grant(const user::Process& controller, const user::Process& compositor);
bool current_display_grant(uint64_t);
void retire(user::Process&);
}

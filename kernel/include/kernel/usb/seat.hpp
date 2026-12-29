// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdint.h>

namespace kernel::vfs {
struct File;
}

namespace kernel::user {
struct Process;
}

namespace kernel::usb::seat {
/** Tie the policy conversation to both images, including while text is active. */
long watch_login(user::Process& controller, user::Process& compositor, vfs::File& channel);
void end_login(user::Process& controller, vfs::File& channel);
// The caller pins the target process and excludes replacement of its image.
long prepare(user::Process& controller, user::Process& compositor, bool session_bound,
             bool prelogin, bool unlocking);
/** The physical login guard outlives both the compositor and the supervisor. */
bool protected_login();
/** Return zero unless the caller is the active, unlocked physical login compositor. */
uint64_t active_login_epoch(const user::Process&);
/** Return the activation of the unlocked desktop for this login, or zero.
 * For policy review only. Never use this to admit compositor-only operations. */
uint64_t desktop_epoch(uint64_t login, uint32_t uid);
/// Lock-free publication check for a previously admitted login, never discovery.
bool current_desktop_epoch(uint64_t epoch);
long guard_control(user::Process&, unsigned operation, uintptr_t request);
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

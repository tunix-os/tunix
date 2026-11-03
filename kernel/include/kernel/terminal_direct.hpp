#pragma once
#include <kernel/service_bindings.hpp>

namespace kernel::terminal::direct {
extern service_binding::Pool bindings;
// Terminal authority changes already hold the gate. They invalidate only this
// policy's pool; generic process and FD changes use service_binding entry points.
void withdraw_all();
void withdraw_process(user::Process&);
void disconnected(); // Broker lock -> short binding index lock; no waiting.
void wake();
long control(unsigned operation, uintptr_t buffer);
}

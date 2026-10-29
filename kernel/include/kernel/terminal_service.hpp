#pragma once
#include <tunix/terminal_service.h>
#include <kernel/ipc.hpp>

namespace kernel::user {
struct Process;
}

namespace kernel::terminal::service {
void input(char);
void lost_input();
bool online();
bool readable();
bool stop_output();
bool diagnostic();
long wait_input(uint64_t epoch);
uint64_t authority_epoch();
void authority_changed();
void discard_input();
void wake();
ipc::PollSource* poll_source();
long call(tunix_terminal_message&);
long control(uint64_t operation, uintptr_t buffer);
void retire(user::Process&);
void output(const uint8_t*, size_t);
}

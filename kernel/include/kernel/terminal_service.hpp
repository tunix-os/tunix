#pragma once
#include <tunix/terminal_service.h>
#include <kernel/ipc.hpp>

namespace kernel::user {
struct Process;
struct Space;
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
ipc::PollSource* poll_source();
long call(tunix_terminal_message&, uint64_t expected_incarnation = 0);
user::Space* pin_owner(uint64_t& incarnation);
bool activate_direct(uint64_t incarnation, uint32_t* open);
bool active_incarnation(uint64_t incarnation);
void kick_direct();
void kick_direct_for(uint64_t terminal);
long control(uint64_t operation, uintptr_t buffer);
void retire(user::Process&);
void output(const uint8_t*, size_t);
}

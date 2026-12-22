// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/terminal_service.h>
#include <kernel/ipc.hpp>

namespace kernel::user {
struct Process;
struct Space;
}

namespace kernel::terminal::service {
long rebind_display(int scope);
long park_display();
void lost_input();
bool online();
bool selected(unsigned vt, uint64_t& generation);
bool readable(unsigned vt = 0);
bool stop_output(unsigned vt = 0);
bool diagnostic();
long wait_input(uint64_t epoch, unsigned vt = 0);
uint64_t authority_epoch(unsigned vt = 0);
void authority_changed(unsigned vt = 0);
void discard_input_loss(unsigned vt = 0);
ipc::PollSource* poll_source(unsigned vt = 0);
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

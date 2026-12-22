// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <tunix/login.h>

namespace kernel::terminal {
struct Instance;
}

namespace kernel::user {
struct Session;
struct Group;
struct Process;

// Process relationship fields are private to the relationship lock. Session
// associations retain dynamic endpoint owners; IDs and shared-ring fields never
// substitute for descriptor or controlling-session authority.
struct TerminalAuthority {
    Session* owner = nullptr;
    Group* foreground = nullptr;
    uint64_t generation = 1;
    // Immutable observation identity; providers must assign distinct nonzero IDs.
    uint64_t device_id = 0;
    const char* device_name = "";
    terminal::Instance* endpoint =
        nullptr; ///< Stable provider object; session association pins its owner.
};

long login_terminal_owner(terminal::Instance&, const tunix_login_terminal&);
/** Check the live login leader and foreground group under relationship exclusion.
 * Returns the physical VT and its current foreground generation on success. */
bool physical_login_foreground(Process&, const tunix_login_identity&, unsigned& vt,
                               uint64_t& generation);
long login_terminal_snapshot(Process&, tunix_login_identity&, bool leader);
long terminal_acquire(TerminalAuthority&, bool explicit_request);
long terminal_alias(TerminalAuthority&);
long terminal_observe(TerminalAuthority&, unsigned command);
long terminal_control(TerminalAuthority&, unsigned command, int32_t group = 0);
enum class TerminalAccess { read, write, control };
long terminal_access(TerminalAuthority&, TerminalAccess, bool stop_background = true);
void terminal_signal(TerminalAuthority&, int signo);
bool terminal_hung_up(const TerminalAuthority&);
/// Retained controlling endpoint, or nullptr. Called outside relationship locks.
terminal::Instance* pin_terminal_instance();
bool terminal_direct_allowed(TerminalAuthority&);
void terminal_owner_exit(Process&);
/// Caller holds this endpoint's Transition; detaches session and signals HUP/CONT.
void terminal_disconnect(TerminalAuthority&);
}

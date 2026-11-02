#pragma once
#include <stdint.h>

namespace kernel::user {
struct Session;
struct Group;
struct Process;

// Boot-owned for the initial console. All fields are private to the process
// relationship lock; neither a userspace PID nor a shared-ring field is authority.
struct TerminalAuthority {
    Session* owner = nullptr;
    Group* foreground = nullptr;
    uint64_t generation = 1;
    // Immutable observation identity; providers must assign distinct nonzero IDs.
    uint64_t device_id = 0;
    const char* device_name = "";
};

long terminal_acquire(TerminalAuthority&, bool explicit_request);
long terminal_alias(TerminalAuthority&);
long terminal_control(TerminalAuthority&, unsigned command, int32_t group = 0);
enum class TerminalAccess { read, write, control };
long terminal_access(TerminalAuthority&, TerminalAccess, bool stop_background = true);
void terminal_signal(TerminalAuthority&, int signo);
bool terminal_hung_up();
bool terminal_direct_allowed(TerminalAuthority&);
void terminal_owner_exit(Process&);
}

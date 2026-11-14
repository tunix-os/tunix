#pragma once
#include <kernel/vfs.hpp>
#include <kernel/terminal_control.hpp>

namespace kernel::terminal {
/** One terminal's session authority and sleepable data/control admission.
 * File pins and controlling-session associations retain the provider owner.
 * Retain callbacks are atomic/nonblocking; release runs outside leaf locks. */
struct Instance {
    user::TerminalAuthority authority; ///< Relationship-lock protected session/foreground state.
    thread::RwLock gate{}; ///< Mediated data admits shared; authority transitions exclude it.
    void* owner = nullptr; ///< Stable backend object; console has boot lifetime.
    void (*retain_owner)(void*) = nullptr;
    void (*release_owner)(void*) = nullptr;
};

Instance& console();
Instance& instance(const vfs::File&);
Instance& instance(user::TerminalAuthority&);
void retain(Instance&);
void release(Instance&);

// Common mapping-enrollment gate precedes each endpoint gate. Ordinary data
// admission uses only the endpoint gate; lifecycle and membership edits take
// both gates before withdrawing affected bindings or changing authority.
void lock_authority();
void unlock_authority();

/** Retained endpoint policy edit. Lock order: common enrollment gate, then
 * endpoint gate. Destruction drops the owner pin after releasing both gates. */
class Transition {
public:
    /// Membership changes select the caller's controlling endpoint under admission.
    explicit Transition(bool withdraw = true);
    explicit Transition(Instance&, bool withdraw = true);
    ~Transition();
    Transition(const Transition&) = delete;
    Transition& operator=(const Transition&) = delete;

private:
    Instance* instance_ = nullptr;
    void enter(bool withdraw);
};
bool direct_allowed();
bool direct_allowed(Instance&);
void hangup();
void hangup(Instance&);
void signal_foreground(int);
long open_alias();
void opened(unsigned flags); // Only after successful tty0 descriptor publication.
void input(char value); // Ordinary kernel thread context, not hard IRQ context.
void lost_input();      // Discard an unfinished line after keyboard queue overflow.
unsigned readiness();
ipc::PollSource* poll_source();
long read(vfs::Transfer& transfer, size_t bytes, bool nonblocking);
long write(vfs::Transfer& transfer, size_t bytes);
long ioctl(Instance&, uint64_t command, vfs::Transfer&, uint64_t argument, bool master = false);
long ioctl(uint64_t command, vfs::Transfer& transfer, uint64_t argument);
}

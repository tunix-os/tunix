#pragma once
#include <kernel/vfs.hpp>

namespace kernel::terminal {
// Sleepable authority gate. Data calls hold a shared lease only through their
// admitted transaction; foreground/owner transitions take the exclusive side.
// Trusted binding adapter uses the same gate, never a parallel authority lock.
void lock_authority();
void unlock_authority();
class Transition {
public:
    explicit Transition(bool withdraw = true);
    ~Transition();
    Transition(const Transition&) = delete;
    Transition& operator=(const Transition&) = delete;
};
bool direct_allowed();
void hangup();
void signal_foreground(int);
long open_alias();
void opened(unsigned flags); // Only after successful tty0 descriptor publication.
void input(char value); // Ordinary kernel thread context, not hard IRQ context.
void lost_input();      // Discard an unfinished line after keyboard queue overflow.
unsigned readiness();
ipc::PollSource* poll_source();
void wake_readers(); // IRQ-safe signal/termination notification.
long read(vfs::Transfer& transfer, size_t bytes, bool nonblocking);
long write(vfs::Transfer& transfer, size_t bytes);
long ioctl(uint64_t command, vfs::Transfer& transfer, uint64_t argument);
}

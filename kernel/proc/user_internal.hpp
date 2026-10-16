#pragma once
#include "internal.hpp"
#include <kernel/user_memory.hpp>
#include <kernel/userspace.hpp>
#include <tunix/abi.h>
#include <kernel/vfs.hpp>
#include <kernel/credentials.hpp>

namespace kernel::user {
constexpr unsigned max_processes = 32, max_signal_depth = 4;
struct Process;

struct SignalSave {
    uintptr_t address = 0;
    uintptr_t shadow_ssp = 0;
    x86::InterruptFrame frame{};
    uint64_t mask = 0;
    alignas(64) uint8_t image[x86::xstate::maximum_bytes]{};
};

struct Task {
    Process* process = nullptr;
    thread::Thread* thread = nullptr;
    Task* next = nullptr;
    thread::WaitQueue* interrupt_wait = nullptr; // Pinned by InterruptWait registration.
    int32_t tid = 0;
    x86::InterruptFrame initial{};
    uint64_t mask = 0, pending = 0;
    bool suspended_mask = false;
    uint64_t previous_mask = 0;
    tunix_siginfo info[65]{};
    uintptr_t clear_tid = 0;
    uintptr_t shadow_base = 0;
    bool terminate = false, exiting = false;
    int exit_status = 0;
    unsigned signal_depth = 0;
    uint64_t syscall_number = UINT64_MAX;
    SignalSave signals[max_signal_depth];
};

struct Actions {
    unsigned references = 1;
    thread::Mutex lock; // Process context only; may cover checked copyout.
    tunix_sigaction entries[65]{};
};

class ActionGuard {
public:
    explicit ActionGuard(thread::Mutex& lock) : lock_(lock) {
        if (!lock_.lock())
            debug::panic("signal", "disposition lock outside thread context");
    }

    ~ActionGuard() {
        lock_.unlock();
    }

private:
    thread::Mutex& lock_;
};

using Files = vfs::Files;
enum class State { building, live, exiting, zombie };

struct Process {
    unsigned references = 1; // Registry plus tasks and temporary lookup pins.
    int32_t pid = 0, parent = 0, group = 0;
    process::Process* kernel_owner = nullptr;
    process::AddressSpace descriptor{process::AddressSpace::Kind::user};
    Space* space = nullptr;
    thread::Mutex image_lock;
    SpinLock tasks_lock; // Membership, pending signals, wait status only.
    Task* tasks = nullptr;
    unsigned task_count = 0;
    State state = State::building;
    bool dying = false, stopped = false, executed = false;
    int status = 0;
    bool stop_event = false, continue_event = false;
    int stop_signal = TU_SIGSTOP;
    bool wait_claimed = false;
    uint64_t pending = 0;
    tunix_siginfo info[65]{};
    Actions* actions = nullptr;
    Files* files = nullptr;
    vfs::Dentry* cwd = nullptr; // Permanent bootstrap node, independently inherited.
    SpinLock authority_lock;
    security::Credentials credentials;
    unsigned creation_mask = 0022;
    bool capability_mode = false; // Irreversible, inherited by every child.
    uint64_t capabilities = 0;    // Explicit device authority, independent of UID.
    thread::WaitQueue events;
};

// Queue lifetime extends through deregistration under tasks_lock. Signal/exit
// wakeups hold that same lock, so no pointer can outlive its blocked operation.
class InterruptWait {
public:
    explicit InterruptWait(thread::WaitQueue& queue);
    ~InterruptWait();
    InterruptWait(const InterruptWait&) = delete;
    InterruptWait& operator=(const InterruptWait&) = delete;

private:
    Task& task_;
};

security::Credentials credentials(Process& process);
bool capability_mode(Process& process);
long credential_syscall(int operation, uint64_t a, uint64_t b, uint64_t c);
Task* current_task();
Process* lookup(int32_t pid);

struct Snapshot {
    Process* entries[max_processes]{};

    Process** begin() {
        return entries;
    }

    Process** end() {
        return entries + max_processes;
    }
};

Snapshot process_snapshot(); // Each non-null entry owns a lookup pin.
void put(Process& process);
int32_t allocate_id();
long create_child(x86::InterruptFrame& frame, uint64_t flags, uintptr_t stack, uintptr_t parent_tid,
                  uintptr_t child_tid, uintptr_t tls);
long wait_child(int32_t pid, uintptr_t status, unsigned options);
[[noreturn]] void exit_task(int status, bool group);
void terminate(Process& process, int status);
long execute_image(x86::InterruptFrame& frame, uintptr_t path, uintptr_t argv, uintptr_t envp);
long process_group(int operation, int32_t pid, int32_t group);
void send_child_event(Process& process, int code, int status);
void discard_child_statuses(Process& parent);
long signal_action(int signo, uintptr_t action, uintptr_t previous);
long signal_mask(int how, uintptr_t mask, uintptr_t previous);
long signal_pending(uintptr_t mask);
long signal_suspend(uintptr_t mask, bool pause);
long signal_send(int32_t pid, int signo, int32_t tid = 0);
long signal_return(x86::InterruptFrame& frame);
void deliver_signals(x86::InterruptFrame& frame);
void post_signal(Process& process, int signo, const tunix_siginfo& info, Task* target = nullptr);
void wake_interruptible(Process& process);
bool no_zombie(Process& process);
long futex(uintptr_t address, int operation, uint64_t value, uintptr_t timeout);
void futex_wake_address(Space& space, uintptr_t address);
void wake_futex_waiters();
bool futex_statistics(tunix_futex_stats&);
long file_syscall(int operation, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
long irq_call(int operation, uint64_t a, uint64_t b, uint64_t c);
void release_interrupts(int32_t pid);
void wake_irq_waiters();
}

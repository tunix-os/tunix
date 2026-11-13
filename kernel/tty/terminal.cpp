#include <kernel/terminal_direct.hpp>
#include <kernel/terminal.hpp>
#include <kernel/terminal_control.hpp>
#include <kernel/terminal_service.hpp>
#include <kernel/debug.hpp>

namespace kernel::terminal {
namespace {
constinit user::TerminalAuthority authority{nullptr, nullptr, 1, 1, "tty0"};
thread::RwLock authority_gate;

class Admission {
    unsigned token_ = 0;
    bool held_ = true;

public:
    Admission() {
        if (!authority_gate.lock_shared(token_))
            debug::panic("tty", "admission outside thread context");
    }

    Admission(const Admission&) = delete;
    Admission& operator=(const Admission&) = delete;

    void release() {
        if (held_) {
            held_ = false;
            authority_gate.unlock_shared(token_);
        }
    }

    ~Admission() {
        release();
    }
};
}

void lock_authority() {
    if (!authority_gate.lock())
        debug::panic("tty", "transition outside thread context");
}

void unlock_authority() { authority_gate.unlock(); }

Transition::Transition(bool withdraw) {
    lock_authority();
    if (withdraw)
        direct::withdraw_all();
}

Transition::~Transition() {
    unlock_authority();
}

bool direct_allowed() {
    return user::terminal_direct_allowed(authority);
}

void hangup() {
    service::discard_input();
    tunix_terminal_message message{};
    message.operation = TU_TERMINAL_RESET;
    service::call(message);
    service::authority_changed();
}

void signal_foreground(int signo) {
    user::terminal_signal(authority, signo);
}

void input(char value) {
    service::input(value);
}

void lost_input() {
    service::lost_input();
}

ipc::PollSource* poll_source() {
    return service::poll_source();
}

unsigned readiness() {
    if (user::terminal_hung_up())
        return TU_POLLHUP;
    return service::online() ? TU_POLLOUT | (service::readable() ? TU_POLLIN : 0) : TU_POLLHUP;
}

long read(vfs::Transfer& transfer, size_t bytes, bool nonblocking) {
    if (!bytes)
        return 0;
    for (;;) {
        Admission admission;
        const auto epoch = service::authority_epoch();
        const auto access = user::terminal_access(authority, user::TerminalAccess::read);
        if (access)
            return access;
        tunix_terminal_message message{};
        message.operation = TU_TERMINAL_READ;
        message.size = bytes < TU_TERMINAL_TRANSFER ? bytes : size_t(TU_TERMINAL_TRANSFER);
        const auto result = service::call(message);
        if (result == -TU_EAGAIN) {
            if (nonblocking)
                return result;
            admission.release();
            const auto wait = service::wait_input(epoch);
            if (wait)
                return wait;
            continue;
        }
        if (result < 0)
            return result;
        if (result > long(message.size) || message.size > TU_TERMINAL_TRANSFER)
            return -TU_EIO;
        const bool copied =
            !result || transfer.out(transfer.context, 0, message.data, size_t(result));
        tunix_terminal_message acknowledgment{};
        acknowledgment.operation = TU_TERMINAL_ACK;
        acknowledgment.token = message.token;
        acknowledgment.argument = copied;
        service::call(acknowledgment);
        // Never retry a delivery whose acknowledgment was lost. The service
        // owns its credit until completion or incarnation retirement.
        if (!copied)
            return -TU_EFAULT;
        return nonblocking && !result && message.argument ? -TU_EAGAIN : result;
    }
}

long write(vfs::Transfer& transfer, size_t bytes) {
    size_t done = 0;
    while (done < bytes) {
        Admission admission;
        const auto access =
            user::terminal_access(authority, user::TerminalAccess::write, service::stop_output());
        if (access)
            return done ? long(done) : access;
        tunix_terminal_message message{};
        message.operation = TU_TERMINAL_WRITE;
        message.size =
            bytes - done < TU_TERMINAL_TRANSFER ? bytes - done : size_t(TU_TERMINAL_TRANSFER);
        if (!transfer.in(transfer.context, done, message.data, message.size))
            return done ? long(done) : -TU_EFAULT;
        long result;
        // Early diagnostics and service diagnostics cannot depend on the line
        // worker they are starting/reporting. Kernel printf uses its own sinks.
        if (service::diagnostic()) {
            service::output(message.data, message.size);
            result = message.size;
        } else {
            result = service::call(message);
        }
        if (result <= 0)
            return done ? long(done) : result;
        if (result > long(message.size))
            return done ? long(done) : -TU_EIO;
        done += size_t(result);
        if (thread::interruption_pending())
            break;
    }
    return long(done);
}

long open_alias() {
    return user::terminal_alias(authority);
}

void opened(unsigned flags) {
    if (!(flags & TU_O_NOCTTY)) {
        Transition transition;
        user::terminal_acquire(authority, false);
        service::authority_changed();
    }
}

long ioctl(uint64_t command, vfs::Transfer& transfer, uint64_t argument) {
    if (command == TU_TIOCSCTTY) {
        Transition transition;
        const auto result =
            argument ? -TU_EINVAL : user::terminal_control(authority, unsigned(command));
        if (!result)
            service::authority_changed();
        return result;
    }
    if (command == TU_TIOCSPGRP) {
        int32_t group;
        if (!transfer.in(transfer.context, 0, &group, sizeof(group)))
            return -TU_EFAULT;
        Transition transition;
        const auto result = user::terminal_control(authority, unsigned(command), group);
        if (!result)
            service::authority_changed();
        return result;
    }
    if (command == TU_TIOCGPGRP || command == TU_TIOCGSID) {
        const auto value = user::terminal_control(authority, unsigned(command));
        if (value < 0)
            return value;
        const int32_t group = int32_t(value);
        return transfer.out(transfer.context, 0, &group, sizeof(group)) ? 0 : -TU_EFAULT;
    }
    tunix_terminal_message message{};
    if (command == TU_TCXONC || command == TU_TIOCSWINSZ) {
        // The fixed keyboard/display console has no flow-controlled serial
        // peer or resizable viewport. Recognize requests without claiming a
        // successful state change; tty authority still precedes control work.
        Admission admission;
        const auto access = user::terminal_access(authority, user::TerminalAccess::control);
        if (access)
            return access;
        return command == TU_TCXONC && argument > 3 ? -TU_EINVAL : -TU_ENOTSUP;
    }
    if (command == TU_TIOCGWINSZ) {
        message.operation = TU_TERMINAL_SIZE;
    } else if (command == TU_TCGETS) {
        message.operation = TU_TERMINAL_GET;
    } else if (command == TU_TCDRAIN) {
        message.operation = TU_TERMINAL_DRAIN;
    } else if (command == TU_TCFLSH) {
        if (argument > TU_TCIOFLUSH)
            return -TU_EINVAL;
        message.operation = TU_TERMINAL_FLUSH;
        message.argument = argument;
    } else if (command == TU_TCSETS || command == TU_TCSETSW || command == TU_TCSETSF) {
        message.operation = TU_TERMINAL_SET;
        message.argument = command;
        if (!transfer.in(transfer.context, 0, &message.settings, sizeof(message.settings)))
            return -TU_EFAULT;
    } else {
        return -TU_ENOTTY;
    }
    Admission admission;
    if (command != TU_TCGETS && command != TU_TIOCGWINSZ) {
        const auto access = user::terminal_access(authority, user::TerminalAccess::control);
        if (access)
            return access;
    }
    const auto result = service::call(message);
    if (result < 0)
        return result;
    if (command == TU_TIOCGWINSZ) {
        tunix_winsize size{};
        if (message.size != sizeof(size))
            return -TU_EIO;
        __builtin_memcpy(&size, message.data, sizeof(size));
        if (!size.ws_row || !size.ws_col)
            return -TU_EIO;
        return transfer.out(transfer.context, 0, &size, sizeof(size)) ? 0 : -TU_EFAULT;
    }
    if (command == TU_TCGETS &&
        !transfer.out(transfer.context, 0, &message.settings, sizeof(message.settings)))
        return -TU_EFAULT;
    return 0;
}
}

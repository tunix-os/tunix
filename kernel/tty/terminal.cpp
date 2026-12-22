// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/login.h>
#include <tunix/display_console.h>
#include <tunix/display_metadata.h>
#include "../proc/user_internal.hpp"
#include <kernel/heap.hpp>
#include <new>
#include <kernel/terminal_direct.hpp>
#include <kernel/terminal.hpp>
#include <kernel/terminal_control.hpp>
#include <kernel/terminal_service.hpp>
#include <kernel/debug.hpp>
#include <kernel/pty.hpp>

namespace kernel::terminal {
namespace {
constinit Instance consoles[TU_TERMINAL_VT_COUNT]{
    {.authority = {nullptr, nullptr, 1, 1, "tty0", &consoles[0]}, .physical_index = 0}};
char console_names[TU_TERMINAL_VT_COUNT - 1][6];
auto& console_instance = consoles[0];
// Serializes mapping enrollment/lifecycle, never ordinary endpoint data calls.
thread::RwLock binding_gate;
auto& authority = console_instance.authority;

/** Per-open physical terminal identity. Dup/fork retain this epoch; only
 * kernel-created boot sinks use zero, never ordinary user opens. */
struct Description {
    Instance* target;
    uint64_t epoch;
};

class Admission {
    Instance& instance_;
    unsigned token_ = 0;
    bool held_ = true;

public:
    explicit Admission(Instance& instance = console_instance) : instance_(instance) {
        if (!instance_.gate.lock_shared(token_))
            debug::panic("tty", "admission outside thread context");
    }

    Admission(const Admission&) = delete;
    Admission& operator=(const Admission&) = delete;

    void release() {
        if (held_) {
            held_ = false;
            instance_.gate.unlock_shared(token_);
        }
    }

    ~Admission() {
        release();
    }
};
}

void lock_authority() {
    if (!binding_gate.lock())
        debug::panic("tty", "transition outside thread context");
}

void unlock_authority() {
    binding_gate.unlock();
}

void initialize_consoles() {
    for (unsigned index = 1; index < TU_TERMINAL_VT_COUNT; ++index) {
        auto& target = consoles[index];
        auto& name = console_names[index - 1];
        tunix_terminal_vt_name(index, name);
        target.physical_index = index;
        target.authority = {nullptr, nullptr, 1, tunix_terminal_vt_wire(index), name, &target};
    }
}

Instance& console(unsigned index) {
    if (index >= TU_TERMINAL_VT_COUNT)
        debug::panic("tty", "invalid physical console index");
    return consoles[index];
}

bool physical(const Instance& target) {
    return target.physical_index < TU_TERMINAL_VT_COUNT;
}

unsigned console_index(const Instance& target) {
    if (!physical(target))
        debug::panic("tty", "physical index requested for PTY");
    return target.physical_index;
}

uint64_t wire(const Instance& target) {
    return tunix_terminal_vt_wire(console_index(target));
}

Instance& instance(const vfs::File& file) {
    auto* endpoint = pty::endpoint(file);
    return endpoint       ? *endpoint
           : file.context ? *static_cast<Description*>(file.context)->target
                          : console_instance;
}

Instance& instance(user::TerminalAuthority& target) {
    if (!target.endpoint)
        debug::panic("tty", "terminal authority has no endpoint");
    return *target.endpoint;
}

uint64_t description_epoch(const vfs::File& file) {
    return file.context ? static_cast<const Description*>(file.context)->epoch : 0;
}

bool description_live(const vfs::File& file) {
    const auto epoch = description_epoch(file);
    return !epoch || epoch == __atomic_load_n(&instance(file).open_epoch, __ATOMIC_ACQUIRE);
}

void bootstrap_description(vfs::File& file) {
    if (file.context)
        static_cast<Description*>(file.context)->epoch = 0;
}

void close_description(vfs::File& file) {
    if (file.context)
        memory::deallocate(file.context);
    file.context = nullptr;
}

long open_description(vfs::File& file, Instance& target, unsigned flags,
                      const security::Credentials& credentials, bool alias) {
    auto* memory = kernel::memory::allocate(sizeof(Description), alignof(Description));
    if (!memory)
        return -TU_ENOMEM;
    long error = 0;
    uint64_t epoch = 0;
    {
        Admission admission(target);
        if (alias)
            error = user::terminal_alias(target.authority);
        if (!error) {
            LockedIrq guard(target.metadata_lock);
            const auto access = flags & TU_O_ACCMODE;
            const unsigned wanted =
                (access != TU_O_WRONLY ? 4u : 0u) | (access != TU_O_RDONLY ? 2u : 0u);
            if (!alias && !credentials.allows(TU_S_IFCHR | target.inode_mode, target.inode_uid,
                                              target.inode_gid, wanted))
                error = -TU_EACCES;
            epoch = target.open_epoch;
            if (epoch == UINT64_MAX)
                error = -TU_ENFILE;
        }
    }
    if (error) {
        kernel::memory::deallocate(memory);
        return error;
    }
    file.context = new (memory) Description{&target, epoch};
    return 0;
}

void retire_description_epoch(Instance& target) {
    if (!physical(target))
        return;
    LockedIrq guard(target.metadata_lock);
    target.inode_uid = target.inode_gid = 0;
    target.inode_mode = 0600;
    const auto epoch = __atomic_load_n(&target.open_epoch, __ATOMIC_RELAXED);
    if (epoch != UINT64_MAX)
        __atomic_store_n(&target.open_epoch, epoch + 1, __ATOMIC_RELEASE);
}

void metadata(Instance& target, tunix_stat& result) {
    LockedIrq guard(target.metadata_lock);
    result.st_uid = target.inode_uid;
    result.st_gid = target.inode_gid;
    result.st_mode = TU_S_IFCHR | target.inode_mode;
}

void retain(Instance& target) {
    if (target.retain_owner)
        target.retain_owner(target.owner);
}

void release(Instance& target) {
    if (target.release_owner)
        target.release_owner(target.owner);
}

void Transition::enter(bool withdraw) {
    if (!instance_->gate.lock())
        debug::panic("tty", "transition outside thread context");
    if (withdraw) {
        // Emulator masters retain descriptor authority across slave foreground edits.
        direct::bindings.withdraw_matching(
            [](const vfs::File& file, const void* target) {
                return &instance(file) == target && !pty::master(file);
            },
            instance_);
    }
}

Transition::Transition(bool withdraw) {
    lock_authority();
    instance_ = user::pin_terminal_instance();
    if (!instance_)
        instance_ = &console_instance;
    enter(withdraw);
}

Transition::Transition(Instance& target, bool withdraw) : instance_(&target) {
    retain(target);
    lock_authority();
    enter(withdraw);
}

Transition::~Transition() {
    instance_->gate.unlock();
    unlock_authority();
    release(*instance_);
}

bool direct_allowed(Instance& target) {
    return user::terminal_direct_allowed(target.authority);
}

bool direct_allowed() {
    return direct_allowed(console_instance);
}

void hangup(Instance& target) {
    if (!physical(target)) {
        pty::reset(target);
        return;
    }
    service::discard_input_loss(console_index(target));
    tunix_terminal_message message{};
    message.terminal = wire(target);
    message.operation = TU_TERMINAL_RESET;
    service::call(message);
    service::authority_changed(console_index(target));
}

void hangup() {
    hangup(console_instance);
}

void signal_foreground(int signo, unsigned index) {
    user::terminal_signal(console(index).authority, signo);
}

void lost_input() {
    service::lost_input();
}

ipc::PollSource* poll_source(Instance& target) {
    return service::poll_source(console_index(target));
}

unsigned readiness(Instance& target) {
    if (user::terminal_hung_up(target.authority))
        return TU_POLLHUP;
    return service::online()
               ? TU_POLLOUT | (service::readable(console_index(target)) ? TU_POLLIN : 0)
               : TU_POLLHUP;
}

long read(Instance& target, vfs::Transfer& transfer, size_t bytes, bool nonblocking,
          uint64_t epoch) {
    if (!bytes)
        return 0;
    for (;;) {
        Admission admission(target);
        if (epoch && epoch != __atomic_load_n(&target.open_epoch, __ATOMIC_ACQUIRE))
            return 0;
        const auto input_epoch = service::authority_epoch(console_index(target));
        const auto access = user::terminal_access(target.authority, user::TerminalAccess::read);
        if (access)
            return access;
        tunix_terminal_message message{};
        message.terminal = wire(target);
        message.operation = TU_TERMINAL_READ;
        message.size = bytes < TU_TERMINAL_TRANSFER ? bytes : size_t(TU_TERMINAL_TRANSFER);
        const auto result = service::call(message);
        if (result == -TU_EAGAIN) {
            if (nonblocking)
                return result;
            admission.release();
            const auto wait = service::wait_input(input_epoch, console_index(target));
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
        acknowledgment.terminal = wire(target);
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

long write(Instance& target, vfs::Transfer& transfer, size_t bytes, uint64_t epoch) {
    size_t done = 0;
    while (done < bytes) {
        Admission admission(target);
        if (epoch && epoch != __atomic_load_n(&target.open_epoch, __ATOMIC_ACQUIRE))
            return done ? long(done) : -TU_EIO;
        const auto access = user::terminal_access(target.authority, user::TerminalAccess::write,
                                                  service::stop_output(console_index(target)));
        if (access)
            return done ? long(done) : access;
        tunix_terminal_message message{};
        message.terminal = wire(target);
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

void opened(Instance& target, unsigned flags) {
    if (!(flags & TU_O_NOCTTY)) {
        Transition transition(target);
        user::terminal_acquire(target.authority, false);
        service::authority_changed(console_index(target));
    }
}

long ioctl(uint64_t command, vfs::Transfer& transfer, uint64_t argument, uint64_t epoch) {
    return ioctl(console_instance, command, transfer, argument, false, epoch);
}

long ioctl(Instance& target, uint64_t command, vfs::Transfer& transfer, uint64_t argument,
           bool master, uint64_t epoch) {
    auto live = [&] {
        return !epoch || epoch == __atomic_load_n(&target.open_epoch, __ATOMIC_ACQUIRE);
    };
    if (!live())
        return -TU_EIO;
    auto& authority = target.authority;
    const bool physical = terminal::physical(target);
    if (command == TUNIX_TTY_SET_OWNER) {
        tunix_login_terminal owner{};
        if (!transfer.in(transfer.context, 0, &owner, sizeof(owner)))
            return -TU_EFAULT;
        if (owner.version != TUNIX_LOGIN_VERSION || owner.size != sizeof(owner) || owner.reserved ||
            owner.uid == UINT32_MAX || owner.gid == UINT32_MAX || (owner.mode & ~0777u))
            return -TU_EINVAL;
        return user::login_terminal_owner(target, owner);
    }

    auto call = [&](tunix_terminal_message& message) {
        message.peer = master; // Trusted side from this file description, never caller bytes.
        if (physical)
            message.terminal = wire(target);
        return physical ? service::call(message) : pty::call(target, message);
    };
    if (command == TU_DISPLAY_TIMING_IOCTL) {
        if (!physical || master)
            return -TU_ENOTTY;
        tunix_display_timing_control timing{};
        if (!transfer.in(transfer.context, 0, &timing, sizeof(timing)))
            return -TU_EFAULT;
        const bool setting = timing.operation == TU_DISPLAY_TIMING_SET;
        if (!setting && timing.operation != TU_DISPLAY_TIMING_QUERY)
            return -TU_EINVAL;
        if (setting && !user::may_administer_machine(*user::current_task()->process))
            return -TU_EPERM;
        Admission admission(target);
        if (!live())
            return -TU_EIO;
        tunix_terminal_message message{};
        static_assert(sizeof(timing) <= sizeof(message.data));
        message.operation = TU_TERMINAL_MODE;
        message.size = sizeof(timing);
        __builtin_memcpy(message.data, &timing, sizeof(timing));
        const auto result = call(message);
        if (result < 0 || setting)
            return result;
        if (message.size != sizeof(timing))
            return -TU_EIO;
        return transfer.out(transfer.context, 0, message.data, sizeof(timing)) ? 0 : -TU_EFAULT;
    }
    if (command == TU_DISPLAY_CONSOLE_IOCTL) {
        if (!physical || master)
            return -TU_ENOTTY;
        tunix_display_console mode{};
        if (!transfer.in(transfer.context, 0, &mode, sizeof(mode)))
            return -TU_EFAULT;
        if (mode.version != 1 || mode.connector || mode.column || mode.row || mode.flexible ||
            (mode.operation != TU_DISPLAY_CONSOLE_QUERY &&
             mode.operation != TU_DISPLAY_CONSOLE_SET))
            return -TU_EINVAL;
        const bool setting = mode.operation == TU_DISPLAY_CONSOLE_SET;
        if (setting && !user::may_administer_machine(*user::current_task()->process))
            return -TU_EPERM;
        if (!setting && (mode.width || mode.height))
            return -TU_EINVAL;
        Admission admission(target);
        if (!live())
            return -TU_EIO;
        tunix_terminal_message message{};
        message.operation = TU_TERMINAL_MODE;
        message.size = sizeof(mode);
        __builtin_memcpy(message.data, &mode, sizeof(mode));
        const auto result = call(message);
        if (result < 0 || setting)
            return result;
        if (message.size != sizeof(mode))
            return -TU_EIO;
        return transfer.out(transfer.context, 0, message.data, sizeof(mode)) ? 0 : -TU_EFAULT;
    }
    if (command == TU_TIOCSCTTY) {
        if (master)
            return -TU_ENOTTY;
        Transition transition(target);
        if (!live())
            return -TU_EIO;
        const auto result =
            argument ? -TU_EINVAL : user::terminal_control(authority, unsigned(command));
        if (!result) {
            if (physical)
                service::authority_changed(console_index(target));
            else
                pty::changed(target);
        }
        return result;
    }
    if (command == TU_TIOCSPGRP) {
        int32_t group;
        if (!transfer.in(transfer.context, 0, &group, sizeof(group)))
            return -TU_EFAULT;
        Transition transition(target);
        if (!live())
            return -TU_EIO;
        const auto result = user::terminal_control(authority, unsigned(command), group);
        if (!result) {
            if (physical)
                service::authority_changed(console_index(target));
            else
                pty::changed(target);
        }
        return result;
    }
    if (command == TU_TIOCGPGRP || command == TU_TIOCGSID) {
        Admission admission(target);
        if (!live())
            return -TU_EIO;
        const auto value = master ? user::terminal_observe(authority, unsigned(command))
                                  : user::terminal_control(authority, unsigned(command));
        if (value < 0)
            return value;
        const int32_t group = int32_t(value);
        return transfer.out(transfer.context, 0, &group, sizeof(group)) ? 0 : -TU_EFAULT;
    }
    tunix_terminal_message message{};
    if (command == TU_TCXONC) {
        // The keyboard/display console has no flow-controlled serial peer.
        Admission admission(target);
        if (!live())
            return -TU_EIO;
        const auto access = user::terminal_access(authority, user::TerminalAccess::control);
        if (access)
            return access;
        return command == TU_TCXONC && argument > 3 ? -TU_EINVAL : -TU_ENOTSUP;
    }
    if (command == TU_TIOCSWINSZ) {
        message.operation = TU_TERMINAL_RESIZE;
        message.size = sizeof(tunix_winsize);
        if (!transfer.in(transfer.context, 0, message.data, message.size))
            return -TU_EFAULT;
    } else if (command == TU_TIOCGWINSZ) {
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
    Admission admission(target);
    if (!live())
        return -TU_EIO;
    if (!master && command != TU_TCGETS && command != TU_TIOCGWINSZ) {
        const auto access = user::terminal_access(authority, user::TerminalAccess::control);
        if (access)
            return access;
    }
    const auto result = call(message);
    if (result < 0)
        return result;
    if (command == TU_TIOCGWINSZ) {
        tunix_winsize size{};
        if (message.size != sizeof(size))
            return -TU_EIO;
        __builtin_memcpy(&size, message.data, sizeof(size));
        if (physical && (!size.ws_row || !size.ws_col))
            return -TU_EIO;
        return transfer.out(transfer.context, 0, &size, sizeof(size)) ? 0 : -TU_EFAULT;
    }
    if (command == TU_TIOCSWINSZ && message.argument)
        user::terminal_signal(authority, TU_SIGWINCH);
    if (command == TU_TCGETS &&
        !transfer.out(transfer.context, 0, &message.settings, sizeof(message.settings)))
        return -TU_EFAULT;
    return 0;
}
}

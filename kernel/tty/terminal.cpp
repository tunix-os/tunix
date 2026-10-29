#include <kernel/terminal.hpp>
#include <kernel/terminal_control.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>
#include <kernel/display.hpp>
#include <kernel/serial.hpp>

namespace kernel::terminal {
namespace {
constexpr size_t capacity = 4096, line_capacity = 256;
constexpr uint16_t end_of_file = 256;
constinit user::TerminalAuthority authority;
thread::Mutex state_lock;
thread::WaitQueue readers;
ipc::PollSource poll_events;
tunix_termios settings{};
uint16_t queue[capacity]{};
size_t head = 0, queued = 0;
char line[line_capacity]{};
size_t used = 0;
uint8_t echo_width[line_capacity]{};
uint32_t output_flags = 0;
size_t published = 0;
bool immediate = false;
uint64_t dropped_lines = 0;

void publish() {
    __atomic_store_n(&output_flags, settings.c_oflag, __ATOMIC_RELEASE);
    __atomic_store_n(&published, queued, __ATOMIC_RELEASE);
    __atomic_store_n(&immediate, !(settings.c_lflag & TU_ICANON) && !settings.c_cc[TU_VMIN],
                     __ATOMIC_RELEASE);
    poll_events.notify();
}

void append(uint16_t value) {
    queue[(head + queued++) % capacity] = value;
}

void flush_input() {
    head = queued = used = 0;
    publish();
}

void output(const char* text) {
    char buffer[257];
    size_t used = 0;
    const auto flags = __atomic_load_n(&output_flags, __ATOMIC_ACQUIRE);
    console::Record record;
    for (; *text; ++text) {
        if (*text == '\n' && (flags & TU_OPOST) && (flags & TU_ONLCR))
            buffer[used++] = '\r';
        buffer[used++] = *text;
        if (used >= 254) {
            buffer[used] = 0;
            display::write_terminal(buffer);
            serial::write_raw(buffer);
            used = 0;
        }
    }
    buffer[used] = 0;
    display::write_terminal(buffer);
    serial::write_raw(buffer);
}

void erase_echo(unsigned width) {
    while (width--)
        output("\b \b");
}

unsigned echo(char value) {
    if (value == '\n') {
        output("\n");
        return 0;
    }
    if (value == '\t') {
        output("        ");
        return 8;
    }
    if (uint8_t(value) >= 32 && uint8_t(value) < 127) {
        const char text[]{value, 0};
        output(text);
        return 1;
    }
    return 0;
}

void commit(bool eof) {
    const auto needed = used + (eof ? 1 : 0);
    if (needed > capacity - queued) {
        ++dropped_lines;
        used = 0; // Drop a whole line rather than publishing an unterminated prefix.
        return;
    }
    for (size_t i = 0; i < used; ++i)
        append(uint8_t(line[i]));
    if (eof)
        append(end_of_file);
    used = 0;
}

bool available(void*) {
    return __atomic_load_n(&published, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&immediate, __ATOMIC_ACQUIRE);
}
}

void initialize() {
    settings = {};
    settings.c_iflag = TU_ICRNL;
    settings.c_oflag = TU_OPOST | TU_ONLCR;
    settings.c_lflag = TU_ICANON | TU_ECHO | TU_ECHOE | TU_ECHOK;
    settings.c_cc[TU_VEOF] = 4;
    settings.c_cc[TU_VERASE] = 127;
    settings.c_cc[TU_VKILL] = 21;
    settings.c_cc[TU_VMIN] = 1;
    publish();
}

void input(char value) {
    // One ordinary keyboard worker feeds this terminal. State is serialized
    // with readers/settings, but neither hard IRQs nor read waits own this lock.
    if (!state_lock.lock())
        debug::panic("tty", "input outside thread context");
    if (value == '\r' && (settings.c_iflag & TU_ICRNL))
        value = '\n';
    const bool canonical = settings.c_lflag & TU_ICANON;
    const bool echoing = settings.c_lflag & TU_ECHO;
    if (canonical && settings.c_cc[TU_VERASE] && uint8_t(value) == settings.c_cc[TU_VERASE]) {
        if (used) {
            --used;
            if (echoing && (settings.c_lflag & TU_ECHOE))
                erase_echo(echo_width[used]);
            else if (echoing)
                echo(value);
        }
    } else if (canonical && settings.c_cc[TU_VKILL] && uint8_t(value) == settings.c_cc[TU_VKILL]) {
        while (used) {
            --used;
            if (echoing && (settings.c_lflag & TU_ECHOE))
                erase_echo(echo_width[used]);
        }
        if (echoing && (settings.c_lflag & TU_ECHOK))
            output("\n");
    } else if (canonical && settings.c_cc[TU_VEOF] && uint8_t(value) == settings.c_cc[TU_VEOF]) {
        commit(true); // EOF is a boundary, never a byte delivered to the reader.
    } else if (canonical) {
        const bool delimiter =
            value == '\n' || (settings.c_cc[TU_VEOL] && uint8_t(value) == settings.c_cc[TU_VEOL]);
        if (delimiter || used < line_capacity - 1) {
            line[used] = value;
            echo_width[used] =
                (echoing || (value == '\n' && (settings.c_lflag & TU_ECHONL))) ? echo(value) : 0;
            ++used;
        }
        if (delimiter)
            commit(false);
    } else if (queued < capacity) {
        append(uint8_t(value));
        if (echoing)
            echo(value);
    } else
        ++dropped_lines;
    publish();
    state_lock.unlock();
    readers.wake_all();
}

void lost_input() {
    state_lock.lock();
    used = 0;
    ++dropped_lines;
    state_lock.unlock();
}

unsigned readiness() {
    return TU_POLLOUT | ((__atomic_load_n(&published, __ATOMIC_ACQUIRE) ||
                          __atomic_load_n(&immediate, __ATOMIC_ACQUIRE))
                             ? TU_POLLIN
                             : 0);
}

ipc::PollSource* poll_source() {
    return &poll_events;
}

void wake_readers() {
    readers.wake_all();
}

long read(vfs::Transfer& transfer, size_t bytes, bool nonblocking) {
    for (;;) {
        if (!vfs::lock(state_lock))
            return -TU_EINTR;
        if (queued) {
            char buffer[line_capacity];
            size_t count = 0, consume = 0;
            bool boundary = false;
            const bool canonical = settings.c_lflag & TU_ICANON;
            const auto limit = bytes < sizeof(buffer) ? bytes : sizeof(buffer);
            while (consume < queued && count < limit) {
                const auto value = queue[(head + consume) % capacity];
                ++consume;
                if (value == end_of_file) {
                    boundary = true;
                    break;
                }
                buffer[count++] = char(value);
                if (canonical && (value == '\n' ||
                                  (settings.c_cc[TU_VEOL] && value == settings.c_cc[TU_VEOL]))) {
                    boundary = true;
                    break;
                }
            }
            // Consume a trailing EOF boundary along with its final data bytes.
            // A partial line read leaves that boundary for its next read.
            if (!boundary && consume < queued && count == limit &&
                queue[(head + consume) % capacity] == end_of_file)
                ++consume;
            const bool copied = !count || transfer.out(transfer.context, 0, buffer, count);
            if (copied) {
                head = (head + consume) % capacity;
                queued -= consume;
                publish();
            }
            state_lock.unlock();
            return copied ? long(count) : -TU_EFAULT;
        }
        const bool no_wait = immediate;
        state_lock.unlock();
        if (nonblocking)
            return -TU_EAGAIN;
        if (no_wait)
            return 0;
        // Predicate + waiter publication closes the producer/wait race. On
        // EFAULT the staged bytes remain queued; another reader may retry them.
        if (readers.wait(available, nullptr, UINT64_MAX, true) == thread::WaitResult::interrupted)
            return -TU_EINTR;
    }
}

long write(vfs::Transfer& transfer, size_t bytes) {
    size_t done = 0;
    while (done < bytes) {
        char buffer[129];
        const auto count = bytes - done < 128 ? bytes - done : 128;
        if (!transfer.in(transfer.context, done, buffer, count))
            return done ? long(done) : -TU_EFAULT;
        buffer[count] = 0;
        // Console sinks consume C strings; retain bytes after embedded NULs.
        size_t start = 0;
        for (size_t i = 0; i <= count; ++i)
            if (!buffer[i]) {
                output(buffer + start);
                start = i + 1;
            }
        done += count;
        if (thread::interruption_pending())
            break;
    }
    return long(done);
}

long open_alias() {
    return user::terminal_alias(authority);
}

void opened(unsigned flags) {
    if (!(flags & TU_O_NOCTTY))
        user::terminal_acquire(authority, false);
}

long ioctl(uint64_t command, vfs::Transfer& transfer, uint64_t argument) {
    if (command == TU_TIOCSCTTY)
        return argument ? -TU_EINVAL : user::terminal_control(authority, unsigned(command));
    if (command == TU_TIOCSPGRP) {
        int32_t group;
        if (!transfer.in(transfer.context, 0, &group, sizeof(group)))
            return -TU_EFAULT;
        return user::terminal_control(authority, unsigned(command), group);
    }
    if (command == TU_TIOCGPGRP || command == TU_TIOCGSID) {
        const auto value = user::terminal_control(authority, unsigned(command));
        if (value < 0)
            return value;
        const int32_t group = int32_t(value);
        return transfer.out(transfer.context, 0, &group, sizeof(group)) ? 0 : -TU_EFAULT;
    }
    if (command != TU_TCGETS && command != TU_TCSETS && command != TU_TCSETSW &&
        command != TU_TCSETSF && command != TU_TCFLSH)
        return -TU_ENOTTY;
    tunix_termios next{};
    if (command == TU_TCSETS || command == TU_TCSETSW || command == TU_TCSETSF) {
        if (!transfer.in(transfer.context, 0, &next, sizeof(next)))
            return -TU_EFAULT;
        constexpr unsigned local = TU_ICANON | TU_ECHO | TU_ECHOE | TU_ECHOK | TU_ECHONL;
        // Initial noncanonical scope: VMIN 0/1 and VTIME 0. Reject unsupported
        // timers/signals/baud controls explicitly rather than silently ignoring.
        if ((next.c_iflag & ~unsigned(TU_ICRNL)) ||
            (next.c_oflag & ~unsigned(TU_OPOST | TU_ONLCR)) || next.c_cflag ||
            (next.c_lflag & ~local) || next.c_ispeed || next.c_ospeed || next.c_cc[TU_VMIN] > 1 ||
            next.c_cc[TU_VTIME] || next.c_cc[6] || next.c_cc[7])
            return -TU_EINVAL;
    }
    if (!vfs::lock(state_lock))
        return -TU_EINTR;
    long result = 0;
    if (command == TU_TCGETS) {
        if (!transfer.out(transfer.context, 0, &settings, sizeof(settings)))
            result = -TU_EFAULT;
    } else if (command == TU_TCFLSH) {
        if (argument > TU_TCIOFLUSH)
            result = -TU_EINVAL;
        else if (argument != TU_TCOFLUSH)
            flush_input();
    } else {
        if (command == TU_TCSETSF)
            flush_input();
        // Preserve pending input on a mode change: becoming noncanonical makes
        // an unfinished canonical line readable immediately.
        if ((settings.c_lflag & TU_ICANON) && !(next.c_lflag & TU_ICANON))
            commit(false);
        settings = next;
        publish();
    }
    state_lock.unlock();
    readers.wake_all();
    return result;
}
}

#include "transactions.hpp"
#include <tunix/terminal_service.h>
#include <tunix/service.h>
#include <errno.h>
#include <unistd.h>
#include <string.h>

namespace {
terminal_service::Transactions terminal;
bool tostop = false;

bool drain() {
    tunix_terminal_message message{};
    while ((message.size = terminal.output(message.data, sizeof(message.data)))) {
        if (tunix_terminal_service(TU_TERMINAL_EMIT, &message) < 0 ||
            !terminal.consume_output(message.size))
            return false;
    }
    return true;
}

tunix_termios exported() {
    const auto& s = terminal.settings();
    tunix_termios t{};
    t.c_iflag = s.cr_to_nl ? TU_ICRNL : 0;
    t.c_oflag = (s.output_post ? TU_OPOST : 0) | (s.nl_to_crnl ? TU_ONLCR : 0);
    t.c_lflag = (s.canonical ? TU_ICANON : 0) | (s.echo ? TU_ECHO : 0) |
                (s.erase_echo ? TU_ECHOE : 0) | (s.kill_echo ? TU_ECHOK : 0) |
                (s.echo_newline ? TU_ECHONL : 0) | (s.signals ? TU_ISIG : 0) |
                (s.no_flush ? TU_NOFLSH : 0) | (tostop ? TU_TOSTOP : 0);
    t.c_cc[TU_VINTR] = s.interrupt;
    t.c_cc[TU_VQUIT] = s.quit;
    t.c_cc[TU_VSUSP] = s.suspend;
    t.c_cc[TU_VEOF] = s.eof;
    t.c_cc[TU_VERASE] = s.erase;
    t.c_cc[TU_VKILL] = s.kill;
    t.c_cc[TU_VEOL] = s.eol;
    t.c_cc[TU_VMIN] = s.minimum;
    return t;
}

bool configure(const tunix_termios& t, bool flush) {
    constexpr unsigned local =
        TU_ICANON | TU_ECHO | TU_ECHOE | TU_ECHOK | TU_ECHONL | TU_ISIG | TU_NOFLSH | TU_TOSTOP;
    if ((t.c_iflag & ~unsigned(TU_ICRNL)) || (t.c_oflag & ~unsigned(TU_OPOST | TU_ONLCR)) ||
        (t.c_lflag & ~local) || t.c_cflag || t.c_ispeed || t.c_ospeed || t.c_cc[TU_VMIN] > 1 ||
        t.c_cc[TU_VTIME] || t.c_cc[9] || t.c_cc[10] || t.c_cc[11])
        return false;
    auto s = terminal.settings();
    s.signals = t.c_lflag & TU_ISIG;
    s.no_flush = t.c_lflag & TU_NOFLSH;
    s.interrupt = t.c_cc[TU_VINTR];
    s.quit = t.c_cc[TU_VQUIT];
    s.suspend = t.c_cc[TU_VSUSP];
    s.cr_to_nl = t.c_iflag & TU_ICRNL;
    s.output_post = t.c_oflag & TU_OPOST;
    s.nl_to_crnl = t.c_oflag & TU_ONLCR;
    s.canonical = t.c_lflag & TU_ICANON;
    s.echo = t.c_lflag & TU_ECHO;
    s.erase_echo = t.c_lflag & TU_ECHOE;
    s.kill_echo = t.c_lflag & TU_ECHOK;
    s.echo_newline = t.c_lflag & TU_ECHONL;
    s.eof = t.c_cc[TU_VEOF];
    s.erase = t.c_cc[TU_VERASE];
    s.kill = t.c_cc[TU_VKILL];
    s.eol = t.c_cc[TU_VEOL];
    s.minimum = t.c_cc[TU_VMIN];
    if (terminal.configure(s, flush) != terminal_service::Result::accepted)
        return false;
    tostop = t.c_lflag & TU_TOSTOP;
    return true;
}
}

extern "C" int main(int argc, char** argv) {
    if (argc != 2 || strcmp(argv[1], "--service-bootstrap") ||
        tunix_service_role() != TU_ROLE_TERMINAL)
        return 77;
    if (setsid() < 0)
        return 1;
    if (tunix_terminal_service(TU_TERMINAL_BIND, nullptr) < 0)
        return 1;
    for (;;) {
        tunix_terminal_message m{};
        if (tunix_terminal_service(TU_TERMINAL_NEXT, &m) < 0) {
            if (errno == EINTR)
                continue;
            return 2;
        }
        m.result = 0;
        switch (m.operation) {
        case TU_TERMINAL_INPUT:
            for (unsigned i = 0; i < m.size; ++i) {
                const auto result = terminal.input(m.data[i]);
                if (result.signal != terminal_service::Signal::none) {
                    tunix_terminal_message signal{};
                    signal.argument =
                        result.signal == terminal_service::Signal::interrupt ? TU_SIGINT
                        : result.signal == terminal_service::Signal::quit    ? TU_SIGQUIT
                                                                             : TU_SIGTSTP;
                    if (tunix_terminal_service(TU_TERMINAL_SIGNAL, &signal) < 0)
                        return 5;
                }
                if (result.result == terminal_service::Result::backpressure) {
                    if (!drain())
                        return 3;
                    if (terminal.input(m.data[i]).result != terminal_service::Result::accepted)
                        terminal.lost_input();
                }
            }
            break;
        case TU_TERMINAL_RESET:
            terminal.configure(terminal_service::Settings{}, true);
            terminal.flush_output();
            tostop = false;
            break;
        case TU_TERMINAL_LOST:
            terminal.lost_input();
            break;
        case TU_TERMINAL_READ: {
            const auto read = terminal.begin_read(1, m.size);
            if (read.status != terminal_service::Transactions::Status::ready) {
                m.result = -TU_EAGAIN;
            } else {
                m.size = read.bytes;
                m.token = read.id;
                m.argument = read.idle;
                memcpy(m.data, read.data, read.bytes);
                m.result = read.bytes;
            }
            break;
        }
        case TU_TERMINAL_ACK:
            if (!terminal.finish_read(1, m.token, m.argument != 0))
                m.result = -TU_EINVAL;
            break;
        case TU_TERMINAL_WRITE:
            m.result = terminal.write(m.data, m.size);
            break;
        case TU_TERMINAL_GET:
            m.settings = exported();
            break;
        case TU_TERMINAL_SET:
            if (!configure(m.settings, m.argument == TU_TCSETSF))
                m.result = -TU_EINVAL;
            break;
        case TU_TERMINAL_FLUSH:
            if (m.argument > TU_TCIOFLUSH)
                m.result = -TU_EINVAL;
            else {
                if (m.argument != TU_TCOFLUSH)
                    terminal.flush_input();
                if (m.argument != TU_TCIFLUSH)
                    terminal.flush_output();
            }
            break;
        default:
            m.result = -TU_EINVAL;
            break;
        }
        if (!drain())
            return 3;
        m.readable = terminal.readable();
        m.settings = exported();
        if (tunix_terminal_service(TU_TERMINAL_REPLY, &m) < 0)
            return 4;
    }
}

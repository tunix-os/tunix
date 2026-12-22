// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "transactions.hpp"
#include <tunix/terminal_settings.hpp>
#include <tunix/terminal_service.h>

namespace terminal_service {
/** Owner-confined termios state shared by console and PTY backends.
 * Validation precedes mutation; unsupported timing and serial flow control fail. */
struct Line {
    Transactions terminal;
    bool tostop = false;
    uint32_t control_flags = TU_CS8 | TU_CREAD | TU_CLOCAL;
    uint32_t input_speed = 38400, output_speed = 38400;

    tunix_termios exported() const {
        const auto& s = terminal.settings();
        tunix_termios t{};
        t.c_iflag = (s.cr_to_nl ? TU_ICRNL : 0) | (s.ignore_cr ? TU_IGNCR : 0) |
                    (s.nl_to_cr ? TU_INLCR : 0) | (s.strip ? TU_ISTRIP : 0);
        t.c_cflag = control_flags;
        t.c_ispeed = input_speed;
        t.c_ospeed = output_speed;
        t.c_oflag = (s.output_post ? TU_OPOST : 0) | (s.nl_to_crnl ? TU_ONLCR : 0);
        t.c_lflag = (s.canonical ? TU_ICANON : 0) | (s.echo ? TU_ECHO : 0) |
                    (s.erase_echo ? TU_ECHOE : 0) | (s.kill_echo ? TU_ECHOK : 0) |
                    (s.echo_newline ? TU_ECHONL : 0) | (s.signals ? TU_ISIG : 0) |
                    (s.no_flush ? TU_NOFLSH : 0) | (tostop ? TU_TOSTOP : 0) |
                    (s.extensions ? TU_IEXTEN : 0) | (s.echo_control ? TU_ECHOCTL : 0);
        t.c_cc[TU_VINTR] = s.interrupt;
        t.c_cc[TU_VQUIT] = s.quit;
        t.c_cc[TU_VSUSP] = s.suspend;
        t.c_cc[TU_VEOF] = s.eof;
        t.c_cc[TU_VERASE] = s.erase;
        t.c_cc[TU_VKILL] = s.kill;
        t.c_cc[TU_VEOL] = s.eol;
        t.c_cc[TU_VMIN] = s.minimum;
        t.c_cc[TU_VLNEXT] = s.literal_next;
        return t;
    }

    bool configure(const tunix_termios& t, bool flush) {
        constexpr unsigned local = TU_ICANON | TU_ECHO | TU_ECHOE | TU_ECHOK | TU_ECHONL | TU_ISIG |
                                   TU_NOFLSH | TU_TOSTOP | TU_IEXTEN | TU_ECHOCTL;
        constexpr unsigned control = TU_CSIZE | TU_CREAD | TU_CLOCAL | TU_HUPCL;
        const auto framing = t.c_cflag & TU_CSIZE;
        if ((t.c_iflag & ~unsigned(TU_ICRNL | TU_IGNCR | TU_INLCR | TU_ISTRIP)) ||
            (t.c_oflag & ~unsigned(TU_OPOST | TU_ONLCR)) || (t.c_lflag & ~local) ||
            (t.c_cflag & ~control) || (framing && framing != TU_CS8) ||
            !tunix::terminal::valid_speed(t.c_ispeed) ||
            !tunix::terminal::valid_speed(t.c_ospeed) || t.c_cc[TU_VMIN] > 1 || t.c_cc[TU_VTIME] ||
            t.c_cc[TU_VSTART] || t.c_cc[TU_VSTOP])
            return false;
        auto s = terminal.settings();
        s.signals = t.c_lflag & TU_ISIG;
        s.no_flush = t.c_lflag & TU_NOFLSH;
        s.interrupt = t.c_cc[TU_VINTR];
        s.quit = t.c_cc[TU_VQUIT];
        s.suspend = t.c_cc[TU_VSUSP];
        s.cr_to_nl = t.c_iflag & TU_ICRNL;
        s.ignore_cr = t.c_iflag & TU_IGNCR;
        s.nl_to_cr = t.c_iflag & TU_INLCR;
        s.strip = t.c_iflag & TU_ISTRIP;
        s.extensions = t.c_lflag & TU_IEXTEN;
        s.echo_control = t.c_lflag & TU_ECHOCTL;
        s.literal_next = t.c_cc[TU_VLNEXT];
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
        control_flags = t.c_cflag;
        input_speed = t.c_ispeed;
        output_speed = t.c_ospeed;
        return true;
    }
};
}

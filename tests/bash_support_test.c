// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Run the Bash termios transforms with native layouts. No host tty is used. */
#include <termios.h>

extern int tt_setonechar(struct termios*);
extern int tt_setnoecho(struct termios*);
extern int tt_seteightbit(struct termios*);

int main(void) {
    struct termios terminal = {0};
    terminal.c_iflag = INLCR;
    terminal.c_lflag = ICANON | ECHO | ECHOK | ECHONL;
    if (tt_setonechar(&terminal) || (terminal.c_lflag & ICANON) || terminal.c_iflag != ICRNL ||
        terminal.c_oflag != (OPOST | ONLCR) || terminal.c_cc[VMIN] != 1 ||
        terminal.c_cc[VTIME] != 0) {
        return 1;
    }
    if (tt_setnoecho(&terminal) || terminal.c_lflag != (ISIG | IEXTEN)) {
        return 2;
    }
    terminal.c_iflag |= ISTRIP;
    terminal.c_cflag = PARENB | CREAD;
    if (tt_seteightbit(&terminal) || terminal.c_iflag != ICRNL ||
        terminal.c_cflag != (CS8 | CREAD)) {
        return 3;
    }
    return 0;
}

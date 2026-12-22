// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <termios.h>
#include <signal.h>
#include <unistd.h>
#include <stdio.h>

int main(void) {
    struct termios original, raw, resumed;
    if (tcgetattr(0, &original))
        return 1;
    raw = original;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 1;
    if (tcsetattr(0, TCSANOW, &raw))
        return 2;
    puts("mode-job: stopping in raw mode");
    if (raise(SIGTSTP))
        return 3;
    if (tcgetattr(0, &resumed))
        return 4;
    if (resumed.c_lflag != raw.c_lflag || resumed.c_cc[VMIN] != raw.c_cc[VMIN])
        return 5;
    if (tcsetattr(0, TCSANOW, &original))
        return 6;
    puts("mode-job: foreground modes restored");
    return 0;
}

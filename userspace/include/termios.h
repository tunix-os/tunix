// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>

// Expose supported controls to upstream preprocessor feature checks.
#define NCCS TU_NCCS
#define VINTR TU_VINTR
#define VQUIT TU_VQUIT
#define VSUSP TU_VSUSP
#define VSTART TU_VSTART
#define VSTOP TU_VSTOP
#define VLNEXT TU_VLNEXT
#define ISIG TU_ISIG
#define NOFLSH TU_NOFLSH
#define TOSTOP TU_TOSTOP
#define VEOF TU_VEOF
#define VERASE TU_VERASE
#define VKILL TU_VKILL
#define VMIN TU_VMIN
#define VTIME TU_VTIME
#define VEOL TU_VEOL
#define ICRNL TU_ICRNL
#define IGNBRK TU_IGNBRK
#define BRKINT TU_BRKINT
#define IGNPAR TU_IGNPAR
#define PARMRK TU_PARMRK
#define INPCK TU_INPCK
#define ISTRIP TU_ISTRIP
#define INLCR TU_INLCR
#define IGNCR TU_IGNCR
#define IXON TU_IXON
#define IXANY TU_IXANY
#define IXOFF TU_IXOFF
#define OPOST TU_OPOST
#define ONLCR TU_ONLCR
#define ICANON TU_ICANON
#define ECHO TU_ECHO
#define ECHOE TU_ECHOE
#define ECHOK TU_ECHOK
#define ECHONL TU_ECHONL
#define ECHOCTL TU_ECHOCTL
#define IEXTEN TU_IEXTEN
#define CSIZE TU_CSIZE
#define CS5 TU_CS5
#define CS6 TU_CS6
#define CS7 TU_CS7
#define CS8 TU_CS8
#define CSTOPB TU_CSTOPB
#define CREAD TU_CREAD
#define PARENB TU_PARENB
#define PARODD TU_PARODD
#define HUPCL TU_HUPCL
#define CLOCAL TU_CLOCAL

/* The console is a byte-stream terminal, not a serial UART. Speeds are
 * round-tripped settings and never throttle display or keyboard throughput. */
#define B0 0
#define B50 50
#define B75 75
#define B110 110
#define B134 134
#define B150 150
#define B200 200
#define B300 300
#define B600 600
#define B1200 1200
#define B1800 1800
#define B2400 2400
#define B4800 4800
#define B9600 9600
#define B19200 19200
#define B38400 38400
#define B57600 57600
#define B115200 115200
#define B230400 230400
#define TCSANOW TU_TCSANOW
#define TCSADRAIN TU_TCSADRAIN
#define TCSAFLUSH TU_TCSAFLUSH
#define TCIFLUSH TU_TCIFLUSH
#define TCOFLUSH TU_TCOFLUSH
#define TCIOFLUSH TU_TCIOFLUSH
#define TCOOFF 0
#define TCOON 1
#define TCIOFF 2
#define TCION 3

#define TIOCSCTTY TU_TIOCSCTTY
#define TIOCGPGRP TU_TIOCGPGRP
#define TIOCSPGRP TU_TIOCSPGRP
#define TIOCGSID TU_TIOCGSID

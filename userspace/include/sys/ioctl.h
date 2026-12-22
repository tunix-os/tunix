// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <tunix/ioctl.h>

#define FIONREAD TU_FIONREAD
#define TIOCSCTTY TU_TIOCSCTTY
#define TIOCGPGRP TU_TIOCGPGRP
#define TIOCSPGRP TU_TIOCSPGRP
#define TIOCGSID TU_TIOCGSID

#define TIOCGWINSZ TU_TIOCGWINSZ
#define TIOCSWINSZ TU_TIOCSWINSZ
#define winsize tunix_winsize

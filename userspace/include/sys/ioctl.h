#pragma once
#include <tunix.h>

#define TIOCSCTTY TU_TIOCSCTTY
#define TIOCGPGRP TU_TIOCGPGRP
#define TIOCSPGRP TU_TIOCSPGRP
#define TIOCGSID TU_TIOCGSID

#define TIOCGWINSZ TU_TIOCGWINSZ
#define TIOCSWINSZ TU_TIOCSWINSZ
#define winsize tunix_winsize

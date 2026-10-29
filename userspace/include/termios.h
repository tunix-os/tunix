#pragma once
#include <tunix.h>

// Expose supported controls to upstream preprocessor feature checks.
#define NCCS TU_NCCS
#define VINTR TU_VINTR
#define VQUIT TU_VQUIT
#define VSUSP TU_VSUSP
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
#define OPOST TU_OPOST
#define ONLCR TU_ONLCR
#define ICANON TU_ICANON
#define ECHO TU_ECHO
#define ECHOE TU_ECHOE
#define ECHOK TU_ECHOK
#define ECHONL TU_ECHONL
#define TCSANOW TU_TCSANOW
#define TCSADRAIN TU_TCSADRAIN
#define TCSAFLUSH TU_TCSAFLUSH
#define TCIFLUSH TU_TCIFLUSH
#define TCOFLUSH TU_TCOFLUSH
#define TCIOFLUSH TU_TCIOFLUSH

#define TIOCSCTTY TU_TIOCSCTTY
#define TIOCGPGRP TU_TIOCGPGRP
#define TIOCSPGRP TU_TIOCSPGRP
#define TIOCGSID TU_TIOCGSID

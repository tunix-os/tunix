/* Hosted checks of the actual native Bash objects using Tunix terminal layouts.
 * Only pure attribute transforms and the bounded hostname fallback execute here.
 * Native syscall wrappers and the native startup runtime are never linked. */
#include <termios.h>
#include <errno.h>
#include <string.h>

extern int tt_setonechar(struct termios*);
extern int tt_setnoecho(struct termios*);
extern int tt_seteightbit(struct termios*);
extern int gethostname(char*, size_t);

int main(void) {
    struct termios terminal = {0};
    terminal.c_lflag = ICANON | ECHO | ECHOK | ECHONL;
    if (tt_setonechar(&terminal) || (terminal.c_lflag & ICANON) || terminal.c_iflag != ICRNL ||
        terminal.c_oflag != (OPOST | ONLCR) || terminal.c_cc[VMIN] != 1 ||
        terminal.c_cc[VTIME] != 0) {
        return 1;
    }
    if (tt_setnoecho(&terminal) || terminal.c_lflag) {
        return 2;
    }
    struct termios before = terminal;
    if (tt_seteightbit(&terminal) || memcmp(&before, &terminal, sizeof(terminal))) {
        return 3;
    }
    char name[16];
    for (size_t length = 0; length <= sizeof(name) - 2; ++length) {
        memset(name, 'X', sizeof(name));
        errno = 0;
        const int result = gethostname(name + 1, length);
        if (name[0] != 'X' || name[length + 1] != 'X') {
            return 4;
        }
        if (length < sizeof("unknown")) {
            if (result != -1 || errno != ENAMETOOLONG || name[1] != 'X') {
                return 5;
            }
        } else if (result || strcmp(name + 1, "unknown")) {
            return 6;
        }
    }
    return 0;
}

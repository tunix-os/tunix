#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    char *p = malloc(1024);
    if (!p) return 71;
    memset(p, 'a', 1023);
    p[1023] = 0;
    int okay = strlen(p) == 1023;
    free(p);
    return okay ? 0 : 72;
}

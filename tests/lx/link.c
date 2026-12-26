// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Two builds of the same SONAME expose different symbol versions. Keep
// the ABI signature identical so the version is the only difference.
#ifdef PROVIDER
int answer(void) {
    return PROVIDER;
}
#else
#include <stdio.h>

extern int answer(void);

int main(void) {
    printf("resolved version %d\n", answer());
    return 0;
}
#endif

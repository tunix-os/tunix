// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>

static __thread int value = 7;

static void* worker(void* unused) {
    (void)unused;
    if (value != 7 || errno)
        return (void*)1;
    value = 11;
    return (void*)(long)value;
}

int main(void) {
    char* p = malloc(1024);
    if (!p)
        return 71;
    memset(p, 'a', 1023);
    p[1023] = 0;
    int okay = strlen(p) == 1023;
    char copy[1024];
    void* (*volatile copy_end)(void*, const void*, size_t) = mempcpy;
    okay = okay && copy_end(copy, p, 1024) == copy + 1024 && !memcmp(copy, p, 1024);
    free(p);
    pthread_t thread;
    void* result;
    okay = okay && !pthread_create(&thread, NULL, worker, NULL) && !pthread_join(thread, &result) &&
           result == (void*)11 && value == 7;
    return okay ? 0 : 72;
}

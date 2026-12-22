// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>

/* Unnamed private and process-shared semaphores. Storage cannot be copied while in use. */
typedef struct {
    uint64_t __opaque[2];
} sem_t;

#define SEM_FAILED ((sem_t*)0)
#define SEM_VALUE_MAX 2147483647
#ifdef __cplusplus
extern "C" {
#endif
sem_t* sem_open(const char*, int, ...);
int sem_close(sem_t*);
int sem_unlink(const char*);
int sem_init(sem_t*, int, unsigned);
int sem_destroy(sem_t*);
int sem_wait(sem_t*);
int sem_trywait(sem_t*);
int sem_timedwait(sem_t*, const struct timespec*);
int sem_clockwait(sem_t*, clockid_t, const struct timespec*);
int sem_post(sem_t*);
int sem_getvalue(sem_t*, int*);
#ifdef __cplusplus
}
#endif

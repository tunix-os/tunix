// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/ipc.h>
#define semid_ds tunix_semid_ds
#define sembuf tunix_sembuf

#define SEM_UNDO TU_SEM_UNDO
#define GETPID TU_SEM_GETPID
#define GETVAL TU_GETVAL
#define GETALL TU_GETALL
#define GETNCNT TU_GETNCNT
#define GETZCNT TU_GETZCNT
#define SETVAL TU_SETVAL
#define SETALL TU_SETALL

union semun {
    int val;
    struct semid_ds* buf;
    unsigned short* array;
};
#ifdef __cplusplus
extern "C" {
#endif
int semget(key_t, int nsems, int flags);
int semop(int, struct sembuf*, size_t);
int semctl(int, int semnum, int command, ...);
#ifdef __cplusplus
}
#endif

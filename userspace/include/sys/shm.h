// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/ipc.h>
#define shmid_ds tunix_shmid_ds

#define SHM_RDONLY TU_SHM_RDONLY
#define SHM_RND TU_SHM_RND
#define SHM_DEST TU_SHM_DEST
#define SHMLBA 4096
#ifdef __cplusplus
extern "C" {
#endif
int shmget(key_t, size_t, int flags);
void* shmat(int, const void*, int flags);
int shmdt(const void*);
int shmctl(int, int command, struct shmid_ds*);
#ifdef __cplusplus
}
#endif

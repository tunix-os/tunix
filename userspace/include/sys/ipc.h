// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <tunix/sysv.h>
typedef int32_t key_t;
#define ipc_perm tunix_ipc_perm

#define IPC_PRIVATE TU_IPC_PRIVATE
#define IPC_CREAT TU_IPC_CREAT
#define IPC_EXCL TU_IPC_EXCL
#define IPC_NOWAIT TU_IPC_NOWAIT
#define IPC_RMID TU_IPC_RMID
#define IPC_SET TU_IPC_SET
#define IPC_STAT TU_IPC_STAT

#ifdef __cplusplus
extern "C" {
#endif
key_t ftok(const char*, int);
#ifdef __cplusplus
}
#endif

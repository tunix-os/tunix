// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/ipc.h>
#define msqid_ds tunix_msqid_ds

#define MSG_NOERROR TU_MSG_NOERROR
#ifdef __cplusplus
extern "C" {
#endif
int msgget(key_t, int flags);
int msgctl(int, int command, struct msqid_ds*);
int msgsnd(int, const void*, size_t, int flags);
ssize_t msgrcv(int, void*, size_t, long type, int flags);
#ifdef __cplusplus
}
#endif

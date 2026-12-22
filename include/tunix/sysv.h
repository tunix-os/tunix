// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/* Native layouts for the supported XSI IPC subset, not the Linux binary ABI. */
enum {
    TU_IPC_PRIVATE = 0,
    TU_IPC_CREAT = 01000,
    TU_IPC_EXCL = 02000,
    TU_IPC_NOWAIT = 04000,
    TU_IPC_RMID = 0,
    TU_IPC_SET = 1,
    TU_IPC_STAT = 2,
    TU_SEM_UNDO = 010000,
    TU_SEM_GETPID = 11,
    TU_GETVAL = 12,
    TU_GETALL = 13,
    TU_GETNCNT = 14,
    TU_GETZCNT = 15,
    TU_SETVAL = 16,
    TU_SETALL = 17,
    TU_MSG_NOERROR = 010000
};

struct tunix_ipc_perm {
    uint32_t uid, gid, cuid, cgid, mode;
};

struct tunix_semid_ds {
    struct tunix_ipc_perm sem_perm;
    uint32_t sem_nsems;
    int64_t sem_otime, sem_ctime;
};

struct tunix_sembuf {
    uint16_t sem_num;
    int16_t sem_op;
    int16_t sem_flg;
};

struct tunix_msqid_ds {
    struct tunix_ipc_perm msg_perm;
    uint32_t reserved;
    uint64_t msg_qnum, msg_qbytes, msg_cbytes;
    int32_t msg_lspid, msg_lrpid;
    int64_t msg_stime, msg_rtime, msg_ctime;
};

enum { TU_SHM_RDONLY = 010000, TU_SHM_RND = 020000, TU_SHM_DEST = 01000 };

struct tunix_shmid_ds {
    struct tunix_ipc_perm shm_perm;
    uint32_t reserved;
    uint64_t shm_segsz, shm_nattch;
    int32_t shm_cpid, shm_lpid;
    int64_t shm_atime, shm_dtime, shm_ctime;
};

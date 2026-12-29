// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <tunix/event_files.h>

#define SFD_CLOEXEC O_CLOEXEC
#define SFD_NONBLOCK O_NONBLOCK

/// Linux-compatible 128-byte record. Fields without corresponding Tunix
/// signal information are returned as zero.
struct signalfd_siginfo {
    uint32_t ssi_signo;
    int32_t ssi_errno, ssi_code;
    uint32_t ssi_pid, ssi_uid;
    int32_t ssi_fd;
    uint32_t ssi_tid, ssi_band, ssi_overrun, ssi_trapno;
    int32_t ssi_status, ssi_int;
    uint64_t ssi_ptr, ssi_utime, ssi_stime, ssi_addr;
    uint16_t ssi_addr_lsb, __pad2;
    int32_t ssi_syscall;
    uint64_t ssi_call_addr;
    uint32_t ssi_arch;
    uint8_t __pad[28];
};

#ifdef __cplusplus
extern "C" {
#endif
/// Pass -1 to create, or an existing descriptor to replace its selection.
/// Block the selected signals before creating threads. Reading consumes
/// whole records from the reading task's pending signals.
int signalfd(int fd, const sigset_t* mask, int flags);
#ifdef __cplusplus
}
#endif

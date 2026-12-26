// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

//! Raw Tunix interfaces, generated with libc against the same target headers.
//! Each descriptor is owned on success. The wait API returns a positive
//! errno directly. Other functions return -1 and set thread-local errno.

#![no_std]

#[cfg(not(target_os = "tunix"))]
compile_error!("tunix-sys requires the native Tunix SDK");

pub use libc::{
    TU_RIGHT_ALL, TU_RIGHT_CHDIR, TU_RIGHT_CREATE, TU_RIGHT_EXEC, TU_RIGHT_IOCTL, TU_RIGHT_LINK,
    TU_RIGHT_LOCK, TU_RIGHT_LOOKUP, TU_RIGHT_MAP_READ, TU_RIGHT_MAP_WRITE, TU_RIGHT_METADATA,
    TU_RIGHT_POLL, TU_RIGHT_PTY_PEER, TU_RIGHT_READ, TU_RIGHT_READDIR, TU_RIGHT_RENAME,
    TU_RIGHT_SEAL, TU_RIGHT_SEEK, TU_RIGHT_SETFL, TU_RIGHT_SOCKET_CONTROL, TU_RIGHT_STAT,
    TU_RIGHT_SYNC, TU_RIGHT_TRANSFER, TU_RIGHT_UNLINK, TU_RIGHT_WRITE, TU_SHM_SEAL_EXEC,
    TU_SHM_SEAL_FUTURE_WRITE, TU_SHM_SEAL_GROW, TU_SHM_SEAL_SEAL, TU_SHM_SEAL_SHRINK,
    TU_SHM_SEAL_WRITE, TU_WAIT_MWAITX, TU_WAIT_WAITPKG, TUNIX_WAIT_EVENT, TUNIX_WAIT_LOCK,
    shadow_stack_status, timespec, tunix_cap_enter, tunix_cap_getmode, tunix_channel_pair,
    tunix_device_rights_get, tunix_device_rights_limit, tunix_fd_rights_get, tunix_fd_rights_limit,
    tunix_service_accept, tunix_service_connect, tunix_service_listen, tunix_service_scope,
    tunix_shm_add_seals, tunix_shm_create, tunix_shm_get_seals, tunix_sync_usable_waits,
    tunix_wait_kind, tunix_wait32, tunix_wake32,
};

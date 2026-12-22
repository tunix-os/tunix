// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/** Anonymous pageable file descriptions. No executable mapping authority.
 * The name is a diagnostic label. It never participates in lookup. */
enum { TU_MEMFD_CREATE = 319 };
#define TU_MFD_CLOEXEC 0x0001
#define TU_MFD_ALLOW_SEALING 0x0002
#define TU_MFD_NOEXEC_SEAL 0x0008
#define TU_MEMFD_NAME_MAX 249

/* fcntl numbers match the Linux source interface. Legacy Tunix shared
 * descriptions use their own two-bit ABI, translated at the fd boundary. */
#define TU_F_ADD_SEALS 1033
#define TU_F_GET_SEALS 1034
#define TU_F_SEAL_SEAL 0x01
#define TU_F_SEAL_SHRINK 0x02
#define TU_F_SEAL_GROW 0x04
#define TU_F_SEAL_WRITE 0x08
#define TU_F_SEAL_FUTURE_WRITE 0x10
#define TU_F_SEAL_EXEC 0x20

/* Extra native bits disjoint from TU_SHM_SEAL_WRITE / TU_SHM_SEAL_SEAL. */
#define TU_SHM_SEAL_GROW 0x04
#define TU_SHM_SEAL_SHRINK 0x08
#define TU_SHM_SEAL_FUTURE_WRITE 0x10
#define TU_SHM_SEAL_EXEC 0x20

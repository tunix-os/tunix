// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/** Mark the live descriptors in a TU_CLOSE_RANGE interval for exec.
 * Matches the Linux CLOSE_RANGE_CLOEXEC bit. No implicit unsharing. */
#define TU_CLOSE_RANGE_CLOEXEC (1u << 2)

/** Sparse-file origins for TU_LSEEK. Offsets are absolute bytes.
 * SEEK_HOLE includes the implicit hole at EOF. Both return ENXIO for
 * starting offsets outside [0, size). Errors preserve the file position. */
#define TU_SEEK_DATA 3
#define TU_SEEK_HOLE 4

/** Optional fourth argument of TU_FALLOCATE. Zero preserves the original
 * POSIX allocation contract. Hole punching requires KEEP_SIZE. ZERO_RANGE
 * reserves storage and reads as zero without exposing previous contents. */
#define TU_FALLOC_FL_KEEP_SIZE 0x01
#define TU_FALLOC_FL_PUNCH_HOLE 0x02
#define TU_FALLOC_FL_ZERO_RANGE 0x10

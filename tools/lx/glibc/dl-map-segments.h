/* SPDX-License-Identifier: LGPL-2.1-or-later
   Adapted from GNU C Library 2.43, elf/dl-map-segments.h.
   Copyright (C) 1995-2026 Free Software Foundation, Inc.
   Copyright The GNU Toolchain Authors.
   Copyright (c) 2026 Tunix contributors
   Tunix replaces the mmap sequence with a single immutable image request.
   The dl-load.h interface and elf/dl-unmap-segments.h remain unchanged.  */

#include <dl-load.h>
#include "linux_loader.h"

/* One operation maps the original immutable image with the final PT_LOAD
   permissions, including BSS, alignment and inaccessible gaps.  Never fall
   back to composing executable pages with mmap or mprotect.  */
static __always_inline const char *
_dl_map_segments (struct link_map *l, int fd, const ElfW(Ehdr) *header,
                  int type, const struct loadcmd loadcmds[], size_t nloadcmds,
                  const size_t maplength, bool has_holes, struct link_map *loader)
{
  if (__glibc_unlikely (type != ET_DYN || !nloadcmds || !maplength))
    {
      __set_errno (ENOEXEC);
      return DL_MAP_SEGMENTS_ERROR_MAP_SEGMENT;
    }
  long bias = INTERNAL_SYSCALL_CALL (arch_prctl, TU_LX_MAP_IMAGE_V1, fd);
  if (__glibc_unlikely (INTERNAL_SYSCALL_ERROR_P (bias)))
    {
      __set_errno (INTERNAL_SYSCALL_ERRNO (bias));
      return DL_MAP_SEGMENTS_ERROR_MAP_SEGMENT;
    }

  /* Tunix owns the entire range from the bias, including any leading
     hole.  glibc retires this exact range through _dl_unmap_segments.  */
  l->l_addr = bias;
  l->l_map_start = bias;
  l->l_map_end = bias + loadcmds[0].mapstart + maplength;
  l->l_contiguous = 1;
  for (size_t i = 0; i < nloadcmds; ++i)
    _dl_postprocess_loadcmd (l, header, &loadcmds[i]);
  return NULL;
}
